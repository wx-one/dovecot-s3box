/**
 * The index of a big mailbox, kept in S3 for the next host that needs it.
 *
 * A host without an index for a mailbox builds one from the database: every
 * message, a row each. For half a million that is seconds, and in a cluster
 * where any host may get any user it happens on every host once, again
 * after every restart of a pod whose index is an emptyDir. So the first one
 * to pay for it leaves what it built: dovecot.index and dovecot.index.log,
 * one object, i/<mailbox id>. The next host starts from that and pulls from
 * the database only what changed since - the sync knows how, the index
 * header says up to which modseq it is current.
 *
 * Kept: after a rebuild of at least s3box_index_snapshot messages, and when
 * a host that started from a snapshot pulled more than a quarter of that on
 * top of it - so one that fell far behind is replaced by the host that
 * noticed. A snapshot that is wrong for any reason (another uid_validity,
 * tombstones the janitor removed since) costs no more than having none: the
 * sync finds out and rebuilds as it would have.
 *
 * Object: "S3BOXIDX1", a count, then per file its name and bytes, lengths in
 * host order - an index is only read by the architecture that wrote it, and
 * a host of another one would find the files unusable and rebuild.
 */
#include "lib.h"
#include "buffer.h"
#include "istream.h"
#include "fs-api.h"
#include "mail-index-private.h"
#include "write-full.h"
#include "read-full.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "s3box-storage.h"

#define MAGIC "S3BOXIDX1"

static const char *const snapshot_files[] = {
    "dovecot.index",
    "dovecot.index.log",
};
#define SNAPSHOT_FILES N_ELEMENTS(snapshot_files)

static const char *snapshot_path(struct s3box_mailbox *mbox) {
  return t_strconcat("i/", mbox->id_text, NULL);
}

static const char *index_dir(struct s3box_mailbox *mbox) {

  const char *dir;

  if (mailbox_get_path_to(&mbox->box, MAILBOX_LIST_PATH_TYPE_INDEX, &dir) <= 0)
    return NULL;
  return dir;
}

/* ------------------------------------------------------------------- read */

static bool take(const unsigned char **at, const unsigned char *end,
                 void *into, size_t size) {

  if ((size_t)(end - *at) < size)
    return FALSE;
  memcpy(into, *at, size);
  *at += size;
  return TRUE;
}

/** One file written beside where it goes, then moved there. */
static bool place(const char *dir, const char *name, const unsigned char *data,
                  size_t size) {

  const char *path = t_strconcat(dir, "/", name, NULL);
  const char *temp = t_strconcat(path, ".s3box-snapshot", NULL);
  int fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  bool ok;

  if (fd < 0)
    return FALSE;

  ok = write_full(fd, data, size) == 0 && fdatasync(fd) == 0;

  if (close(fd) < 0)
    ok = FALSE;

  if (ok && rename(temp, path) < 0)
    ok = FALSE;

  if (!ok)
    i_unlink_if_exists(temp);

  return ok;
}

/**
 * Before the index is opened: a host with no index for the mailbox gets the
 * snapshot, if there is one. Quietly nothing when there is none or it will
 * not do - the sync rebuilds then.
 */
void s3box_snapshot_fetch(struct s3box_mailbox *mbox) {

  struct mailbox *box = &mbox->box;
  struct fs_file *file;
  struct istream *input;
  const unsigned char *data, *at, *end;
  const char *dir;
  buffer_t *body;
  size_t size;
  uint32_t count;
  struct stat st;
  bool placed = TRUE;
  ssize_t ret;

  if (mbox->storage->snapshot_min == 0)
    return;

  T_BEGIN {

    dir = index_dir(mbox);

    /* there is an index, current or not: the sync knows what to do */
    if (dir == NULL ||
        stat(t_strconcat(dir, "/dovecot.index", NULL), &st) == 0 ||
        stat(t_strconcat(dir, "/dovecot.index.log", NULL), &st) == 0) {
      placed = FALSE;
    } else {

      file = fs_file_init(mbox->storage->blob_fs, snapshot_path(mbox),
                          FS_OPEN_MODE_READONLY);
      input = fs_read_stream(file, IO_BLOCK_SIZE);
      body = t_buffer_create(1024 * 1024);

      while ((ret = i_stream_read_more(input, &data, &size)) > 0) {
        buffer_append(body, data, size);
        i_stream_skip(input, size);
      }

      if (input->stream_errno != 0) {
        if (input->stream_errno != ENOENT)
          e_warning(box->event, "s3box: no index snapshot: %s",
                    i_stream_get_error(input));
        placed = FALSE;
      }

      i_stream_unref(&input);
      fs_file_deinit(&file);

      at = body->data;
      end = at + body->used;

      if (placed && (body->used < strlen(MAGIC) + sizeof count ||
                     memcmp(at, MAGIC, strlen(MAGIC)) != 0))
        placed = FALSE;

      if (placed) {
        at += strlen(MAGIC);
        placed = take(&at, end, &count, sizeof count) &&
                 count == SNAPSHOT_FILES;
      }

      for (unsigned int i = 0; placed && i < count; i++) {

        uint32_t name_size;
        uint64_t file_size;
        const char *name;

        placed = take(&at, end, &name_size, sizeof name_size) &&
                 name_size < 64 && (size_t)(end - at) >= name_size;
        if (!placed)
          break;

        name = t_strndup(at, name_size);
        at += name_size;
        placed = strcmp(name, snapshot_files[i]) == 0 &&
                 take(&at, end, &file_size, sizeof file_size) &&
                 (uint64_t)(end - at) >= file_size;
        if (!placed)
          break;

        placed = place(dir, name, at, (size_t)file_size);
        at += file_size;
      }

      if (!placed) {
        for (unsigned int i = 0; i < SNAPSHOT_FILES; i++)
          i_unlink_if_exists(t_strconcat(dir, "/", snapshot_files[i], NULL));
      } else {
        e_debug(event_create_passthrough(box->event)
                    ->set_name("s3box_index_snapshot_fetched")
                    ->add_int("bytes", body->used)
                    ->event(),
                "s3box: index from its snapshot (%zu bytes)", body->used);
      }
    }
  } T_END;

  mbox->from_snapshot = placed;
  if (placed)
    mbox->lift_pending = TRUE;
}

/* ------------------------------------------------------------------ write */

static bool append_file(buffer_t *body, const char *dir, const char *name) {

  const char *path = t_strconcat(dir, "/", name, NULL);
  uint32_t name_size = strlen(name);
  uint64_t file_size;
  struct stat st;
  size_t start;
  int fd;
  bool ok;

  fd = open(path, O_RDONLY | O_CLOEXEC);

  if (fd < 0)
    return FALSE;

  if (fstat(fd, &st) < 0) {
    i_close_fd(&fd);
    return FALSE;
  }

  file_size = (uint64_t)st.st_size;
  buffer_append(body, &name_size, sizeof name_size);
  buffer_append(body, name, name_size);
  buffer_append(body, &file_size, sizeof file_size);
  start = body->used;
  ok = pread_full(fd, buffer_append_space_unsafe(body, st.st_size),
                  st.st_size, 0) > 0 || st.st_size == 0;
  i_close_fd(&fd);

  return ok && body->used - start == file_size;
}

/**
 * dovecot.index written out whole. After a rebuild everything is in the
 * log, one transaction of every message, which every process that opens
 * the index would otherwise read again (a third of a second at half a
 * million) until Dovecot gets round to it.
 */
bool s3box_index_write(struct s3box_mailbox *mbox) {

  struct mail_index *index = mbox->box.index;
  struct mail_index_sync_ctx *sync_ctx;
  struct mail_index_view *view;
  struct mail_index_transaction *trans;

  if (mail_index_sync_begin(index, &sync_ctx, &view, &trans, 0) <= 0)
    return FALSE;

  if (index->need_recreate == NULL)
    index->need_recreate = i_strdup("s3box: written whole after a rebuild");

  return mail_index_sync_commit(&sync_ctx) == 0;
}

/**
 * The index as it is now, in S3. dovecot.index is written out whole first -
 * otherwise most of it might only be in the log - and both files are read
 * under the index's sync lock, so no other process changes them meanwhile.
 */
void s3box_snapshot_store(struct s3box_mailbox *mbox) {

  struct mailbox *box = &mbox->box;
  struct mail_index *index = box->index;
  struct mail_index_sync_ctx *sync_ctx;
  struct mail_index_view *view;
  struct mail_index_transaction *trans;
  struct fs_file *file;
  const char *dir;
  buffer_t *body;
  uint32_t count = SNAPSHOT_FILES;
  bool ok = TRUE;

  if (mbox->storage->snapshot_min == 0)
    return;

  T_BEGIN {

    dir = index_dir(mbox);

    if (dir == NULL || !s3box_index_write(mbox))
      ok = FALSE;

    body = t_buffer_create(1024 * 1024);
    buffer_append(body, MAGIC, strlen(MAGIC));
    buffer_append(body, &count, sizeof count);

    if (ok && mail_index_sync_begin(index, &sync_ctx, &view, &trans, 0) > 0) {
      for (unsigned int i = 0; ok && i < SNAPSHOT_FILES; i++)
        ok = append_file(body, dir, snapshot_files[i]);
      mail_index_sync_rollback(&sync_ctx);
    } else {
      ok = FALSE;
    }

    if (ok) {
      file = fs_file_init(mbox->storage->blob_fs, snapshot_path(mbox),
                          FS_OPEN_MODE_REPLACE);
      if (fs_write(file, body->data, body->used) < 0) {
        e_warning(box->event, "s3box: index snapshot not stored: %s",
                  fs_file_last_error(file));
        ok = FALSE;
      }
      fs_file_deinit(&file);
    }

    if (ok) {
      e_debug(event_create_passthrough(box->event)
                  ->set_name("s3box_index_snapshot_stored")
                  ->add_int("bytes", body->used)
                  ->event(),
              "s3box: index snapshot stored (%zu bytes)", body->used);
    }
  } T_END;
}

/** After a sync: whether this index is worth leaving for the next host. */
void s3box_snapshot_consider(struct s3box_mailbox *mbox, bool rebuilt,
                             unsigned int messages) {

  unsigned int min = mbox->storage->snapshot_min;

  if (rebuilt && messages >= S3BOX_INDEX_WRITE_MIN &&
      (min == 0 || messages < min))
    (void)s3box_index_write(mbox);

  if (min == 0)
    return;

  if ((rebuilt && messages >= min) ||
      (mbox->from_snapshot && mbox->pulled > min / 4)) {
    s3box_snapshot_store(mbox);
    mbox->from_snapshot = FALSE;
    mbox->pulled = 0;
  }
}
