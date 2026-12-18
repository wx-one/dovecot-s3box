#ifndef DMS3_HOST_H
#define DMS3_HOST_H

/**
 * meta's task runtime, driven by Dovecot's ioloop.
 *
 * lib-fs asks a driver for an answer and waits for it: `fs_read_stream`,
 * `fs_stat` and the rest return when they have one. Dovecot answers that
 * kind of call itself by creating an ioloop of its own and running it until
 * the work is done - `fs_wait_async`, and lib-http's synchronous requests.
 * This is the same shape for a meta task: the task runs until it parks, the
 * descriptor it parked on goes into a private ioloop, and the loop runs until
 * the task is over. Nothing waits anywhere but in that loop.
 *
 * Returns what `body` returned.
 */
void *dms3Run(void *(*body)(void *), void *argument, const char *what);

#endif
