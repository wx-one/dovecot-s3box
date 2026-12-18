/**
 * The host side of meta's embedded mode, for Dovecot. See host.h.
 *
 * Four hooks, as for nginx (meta_http_nginx.h), and each is one ioloop call:
 *
 *   meta_hostDrive   a task waits on a descriptor   -> io_add, one shot
 *   meta_hostRelease a descriptor is finished with  -> io_remove
 *   meta_hostNotify  a task became runnable          -> an eventfd we watch
 *   meta_hostTimer   a task sleeps                   -> timeout_add_short
 *
 * and after every callback the runnable queue is drained with `meta_enter`,
 * which is what a carrier's loop would have done.
 *
 * Dovecot processes are single threaded and so is this: every hook runs on
 * the thread that called dms3Run. A wake from another thread - libcurl's
 * resolver, a `meta_offload` - arrives through the eventfd.
 */
#include "lib.h"
#include "ioloop.h"

#include <meta_tasks.h>

#include <errno.h>
#include <stdint.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include "host.h"

/** One descriptor a task is waiting on, and the io that watches it. */
typedef struct dms3Watch {
  struct dms3Watch *next;
  int fd;
  struct io *io;
  meta_task_t *task;
} dms3Watch_t;

/** One sleep, kept so that a loop torn down early can take it back. */
typedef struct dms3Sleep {
  struct dms3Sleep *next;
  struct timeout *timeout;
  meta_task_t *task;
} dms3Sleep_t;

/** What one dms3Run is driving. Only one at a time: they do not nest. */
typedef struct {
  struct ioloop *loop;
  meta_task_t *task;
  int over;
  void *(*body)(void *);
  void *argument;
  void *answer;
} dms3Running_t;

static dms3Running_t *running;
static dms3Watch_t *watches;
static dms3Sleep_t *sleeps;
static int nudgeFd = -1;
static int hooked;
static meta_tasks_t scope;

/** Everything that is runnable, entered until nothing is. */
static void drain(void) {

  meta_task_t *task;

  while ((task = meta_takeRunnable()) != NULL)
    meta_enter(task);

  if (running != NULL && running->over)
    io_loop_stop(running->loop);
}

static void ready(dms3Watch_t *watch) {

  meta_task_t *task = watch->task;

  /* one shot: the task asks again if it needs to */
  io_remove(&watch->io);
  watch->task = NULL;

  meta_enter(task);
  drain();
}

static dms3Watch_t *watchOf(int fd) {

  for (dms3Watch_t *at = watches; at != NULL; at = at->next)
    if (at->fd == fd)
      return at;

  return NULL;
}

static void watch(int fd, unsigned events, meta_task_t *task) {

  dms3Watch_t *slot = watchOf(fd);

  if (slot == NULL) {
    slot = i_new(dms3Watch_t, 1);
    slot->fd = fd;
    slot->next = watches;
    watches = slot;
  }

  if (slot->io != NULL)
    io_remove(&slot->io);

  slot->task = task;
  slot->io = io_add(fd, (events & EPOLLOUT) != 0 ? IO_WRITE : IO_READ, ready,
                    slot);
}

static void forget(int fd) {

  for (dms3Watch_t **at = &watches; *at != NULL; at = &(*at)->next) {

    dms3Watch_t *slot = *at;

    if (slot->fd != fd)
      continue;

    if (slot->io != NULL)
      io_remove(&slot->io);

    *at = slot->next;
    i_free(slot);

    return;
  }
}

/** Closed behind our back: the io must not touch the number again. */
static void gone(int fd) {

  for (dms3Watch_t **at = &watches; *at != NULL; at = &(*at)->next) {

    dms3Watch_t *slot = *at;

    if (slot->fd != fd)
      continue;

    if (slot->io != NULL)
      io_remove_closed(&slot->io);

    *at = slot->next;
    i_free(slot);

    return;
  }
}

static void nudge(void) {

  uint64_t one = 1;

  if (nudgeFd >= 0 && write(nudgeFd, &one, sizeof one) != (ssize_t)sizeof one)
    return;
}

static void nudged(void *unused ATTR_UNUSED) {

  uint64_t count;

  if (read(nudgeFd, &count, sizeof count) < 0 && errno != EAGAIN)
    i_error("fs-s3: reading the wake-up eventfd failed: %m");

  drain();
}

static void elapsed(dms3Sleep_t *sleep) {

  meta_task_t *task = sleep->task;

  for (dms3Sleep_t **at = &sleeps; *at != NULL; at = &(*at)->next)
    if (*at == sleep) {
      *at = sleep->next;
      break;
    }

  timeout_remove(&sleep->timeout);
  i_free(sleep);

  meta_enter(task);
  drain();
}

static int delay(long ms, meta_task_t *task) {

  dms3Sleep_t *sleep = i_new(dms3Sleep_t, 1);

  sleep->task = task;
  sleep->timeout = timeout_add_short(ms < 0 ? 0 : (unsigned int)ms, elapsed,
                                     sleep);
  sleep->next = sleeps;
  sleeps = sleep;

  return 1;
}

/** The body, run as the task, and the word that it is over. */
static void *trampoline(void *raw) {

  dms3Running_t *run = raw;

  run->answer = run->body(run->argument);
  run->over = 1;

  return NULL;
}

static void hook(void) {

  if (hooked)
    return;

  nudgeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

  if (nudgeFd < 0)
    i_fatal("fs-s3: eventfd() failed: %m");

  meta_hostDrive(watch);
  meta_hostRelease(forget);
  meta_hostReleaseClosed(gone);
  meta_hostNotify(nudge);
  meta_hostTimer(delay);

  hooked = 1;
}

void *dms3Run(void *(*body)(void *), void *argument, const char *what) {

  dms3Running_t run;
  struct ioloop *previous = current_ioloop;
  struct io *nudgeIo;

  if (running != NULL)
    i_panic("fs-s3: %s started while another operation is running", what);

  hook();

  i_zero(&run);
  run.body = body;
  run.argument = argument;
  run.loop = io_loop_create();
  running = &run;

  nudgeIo = io_add(nudgeFd, IO_READ, nudged, (void *)NULL);

  run.task = meta_spawn(&scope, trampoline, &run, "fs-s3", what);

  if (run.task == NULL)
    i_fatal("fs-s3: out of memory starting %s", what);

  meta_enter(run.task);
  drain();

  if (!run.over)
    io_loop_run(run.loop);

  /**
   * Nothing of this operation may outlive its loop: a watch or a sleep left
   * behind would be an io in a destroyed ioloop. A task that is over has let
   * go of its descriptors already, so anything here is a leftover from a
   * task it started - kept, rather than freed under it, until the next run.
   */
  for (dms3Watch_t *at = watches; at != NULL; at = at->next)
    if (at->io != NULL)
      io_remove(&at->io);

  for (dms3Sleep_t *at = sleeps; at != NULL;) {
    dms3Sleep_t *next = at->next;
    timeout_remove(&at->timeout);
    i_free(at);
    at = next;
  }

  sleeps = NULL;

  io_remove(&nudgeIo);
  meta_forget(run.task);

  running = NULL;

  /* destroyed while it is the current one; that makes `previous` current */
  io_loop_set_current(run.loop);
  io_loop_destroy(&run.loop);

  if (previous != NULL)
    io_loop_set_current(previous);

  return run.answer;
}
