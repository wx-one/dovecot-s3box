/**
 * fs-s3: a Dovecot lib-fs driver that keeps files as objects in S3.
 *
 * lib-fs is the layer Dovecot already puts between its storage and wherever
 * bytes live - attachments (`mail_ext_attachment`), and in Dovecot Pro the
 * whole mailbox. A driver is a table of operations (`struct fs_vfuncs`) and a
 * `fs_class_<name>` symbol in a module Dovecot finds by name: `fs_driver =
 * s3` loads `libfs_s3.so` from the module directory.
 *
 * The operations are answered synchronously, the way fs-dict answers them:
 * each one is an S3 call made by meta_s3.h on a meta task, which host.c runs
 * on a private ioloop until it is over. The process waits in that loop and
 * nowhere else.
 *
 * Paths map to keys one to one, behind `fs_s3_prefix`. Metadata are
 * `x-amz-meta-*` headers, their values percent-escaped so that any byte
 * survives a header; lib-fs' own internal keys never leave the process.
 */
#include "lib.h"
#include "array.h"
#include "buffer.h"
#include "guid.h"
#include "randgen.h"
#include "istream.h"
#include "ostream.h"
#include "settings.h"
#include "module-dir.h"
#include "str.h"
#include "fs-api-private.h"

#include <meta_s3.h>
#include <meta_text.h>

#include "fs-s3-settings.h"
#include "host.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

const char *fs_s3_version = DOVECOT_ABI_VERSION;
extern const struct fs fs_class_s3;

void fs_s3_init(struct module *module);
void fs_s3_deinit(void);

struct s3_fs {
  struct fs fs;
  s3_t store;
  char *prefix;
};

struct s3_fs_file {
  struct fs_file file;
  pool_t pool;
  char *key;
  buffer_t *writeBuffer;

  /* what a HEAD or a GET told us, so a second question costs nothing */
  bool known;
  bool missing;
  uoff_t size;
  time_t mtime;
};

struct s3_fs_iter {
  struct fs_iter iter;
  pool_t pool;
  ARRAY_TYPE(const_string) names;
  unsigned int at;
  bool failed;
};

/* ----------------------------------------------------------- the store */

static struct fs *fs_s3_alloc(void) {

  struct s3_fs *fs = i_new(struct s3_fs, 1);

  fs->fs = fs_class_s3;
  return &fs->fs;
}

static int fs_s3_fs_init(struct fs *_fs,
                         const struct fs_parameters *params ATTR_UNUSED,
                         const char **error_r) {

  struct s3_fs *fs = container_of(_fs, struct s3_fs, fs);
  const struct fs_s3_settings *set;

  if (settings_get(_fs->event, &fs_s3_setting_parser_info, 0, &set, error_r) <
      0)
    return -1;

  if (*set->fs_s3_url == '\0' || *set->fs_s3_bucket == '\0') {
    *error_r = "fs_s3_url and fs_s3_bucket must be set";
    settings_free(set);
    return -1;
  }

  fs->store = meta_s3(set->fs_s3_url, set->fs_s3_bucket)
                  .region(set->fs_s3_region)
                  .keys(set->fs_s3_access_key, set->fs_s3_secret_key)
                  .virtualHosted(set->fs_s3_virtual_host ? 1 : 0)
                  .timeouts((long)set->fs_s3_connect_timeout,
                            (long)set->fs_s3_stall_timeout);

  fs->prefix = i_strdup(set->fs_s3_prefix);
  settings_free(set);

  if (fs->store.broke) {
    *error_r = "fs_s3_url is not http(s)://host[:port][/path], or a value "
               "is longer than an S3 endpoint can have";
    return -1;
  }

  return 0;
}

static void fs_s3_free(struct fs *_fs) {

  struct s3_fs *fs = container_of(_fs, struct s3_fs, fs);

  /* the secret goes with the struct, not into freed memory as it was */
  memset(&fs->store, 0, sizeof fs->store);
  i_free(fs->prefix);
  i_free(fs);
}

static enum fs_properties fs_s3_get_properties(struct fs *fs ATTR_UNUSED) {
  /**
   * RENAME is a server-side copy and a delete, which S3 has no single call
   * for. sdbox wants it - an attachment is saved under a temporary name and
   * renamed once the message has its uid - and a crash between the two
   * leaves the temporary copy behind, not a missing attachment.
   */
  return FS_PROPERTY_METADATA | FS_PROPERTY_STAT | FS_PROPERTY_ITER |
         FS_PROPERTY_RELIABLEITER | FS_PROPERTY_FASTCOPY |
         FS_PROPERTY_COPY_METADATA | FS_PROPERTY_RENAME;
}

/* ------------------------------------------------ the calls, as tasks */

/** One S3 call: what to ask and what came back. */
typedef struct {
  s3_t *store;
  const char *method;
  const char *key;
  const char *copyFrom;

  /* a PUT */
  const void *body;
  size_t length;
  const ARRAY_TYPE(fs_metadata) *metadata;

  fetch_answer_t answer;
} s3Op_t;

/** `x-amz-meta-` and a value any byte can survive in. */
static void metaHeader(fetch_call_t *call, const char *key,
                       const char *value) {

  static const char head[] = "x-amz-meta-";
  char name[256];
  size_t at = sizeof head - 1;
  string_t *escaped = t_str_new(64);

  memcpy(name, head, at);

  for (const char *c = key; *c && at < sizeof name - 1; ++c)
    name[at++] = isalnum((unsigned char)*c) || *c in {'-', '_'}
                     ? (char)tolower((unsigned char)*c)
                     : '-';

  name[at] = '\0';

  for (const unsigned char *c = (const unsigned char *)value; *c; ++c) {
    if (*c >= 0x21 && *c <= 0x7e && *c != '%')
      str_append_c(escaped, (char)*c);
    else
      str_printfa(escaped, "%%%02X", *c);
  }

  *call = call->header(name, str_c(escaped));
}

static void *s3Call(void *raw) {

  s3Op_t *op = raw;
  fetch_call_t call = op->store->call(op->method, op->key);

  if (op->copyFrom != NULL) {

    char escaped[META_S3_ESCAPED];
    char source[META_S3_ESCAPED + META_S3_BUCKET + 2];
    const char *bucket = op->store->bucketName;
    const char *key = escaped;

    if (meta_s3Escape(op->copyFrom, 1, escaped, sizeof escaped) != 0)
      call.broke = 1;

    text_t named = TEXT`/${bucket}/${key}`;
    named.into(source, sizeof source);
    call = call.header("x-amz-copy-source", source).bytes("", 0);
  }

  if (op->metadata != NULL && array_is_created(op->metadata)) {

    const struct fs_metadata *md;

    array_foreach(op->metadata, md) {

      /* lib-fs' own keys describe this process' view, not the object */
      if (strncmp(md->key, FS_METADATA_INTERNAL_PREFIX,
                  strlen(FS_METADATA_INTERNAL_PREFIX)) == 0)
        continue;

      metaHeader(&call, md->key, md->value);
    }

    /* a copy that was given metadata of its own replaces the source's */
    if (op->copyFrom != NULL)
      call = call.header("x-amz-metadata-directive", "REPLACE");
  }

  if (strcmp(op->method, "HEAD") == 0)
    call = call.nobody();

  if (op->body != NULL)
    call = call.bytes(op->body, op->length);

  op->answer = call.send();

  return NULL;
}

/** One call, run to its end on a private ioloop: the answer, the caller's
    to release. */
static fetch_answer_t runOp(s3Op_t *op) {
  dms3Run(s3Call, op, op->method);
  return op->answer;
}

static int errnoFor(const fetch_answer_t *answer) {

  if (answer->failed)
    return EIO;

  switch (answer->status) {
  case 404:
    return ENOENT;
  case 403:
    return EACCES;
  case 409:
  case 412:
    return EEXIST;
  default:
    return EIO;
  }
}

/** fs_set_error from an answer that was not what was wanted. */
static void failedOp(struct event *event, const char *what, const char *key,
                     fetch_answer_t *answer) {

  char code[64];

  if (answer->failed) {
    fs_set_error(event, EIO, "S3 %s %s: %s", what, key, answer->why);
    return;
  }

  meta_s3Code(answer, code, sizeof code);
  fs_set_error(event, errnoFor(answer), "S3 %s %s: %d %s", what, key,
               answer->status, code[0] != '\0' ? code : "");
}

/* ---------------------------------------------------------- files */

static struct fs_file *fs_s3_file_alloc(void) {

  pool_t pool = pool_alloconly_create("fs s3 file", 256);
  struct s3_fs_file *file = p_new(pool, struct s3_fs_file, 1);

  file->pool = pool;
  return &file->file;
}

static const char *keyFor(struct s3_fs *fs, pool_t pool, const char *path) {
  return p_strconcat(pool, fs->prefix, path, NULL);
}

static void fs_s3_file_init(struct fs_file *_file, const char *path,
                            enum fs_open_mode mode,
                            enum fs_open_flags flags ATTR_UNUSED) {

  struct s3_fs_file *file = container_of(_file, struct s3_fs_file, file);
  struct s3_fs *fs = container_of(_file->fs, struct s3_fs, fs);

  if (mode == FS_OPEN_MODE_CREATE_UNIQUE_128) {
    guid_128_t guid;

    random_fill(guid, sizeof guid); /* unique across hosts, unlike
                                       guid_128_generate */
    file->file.path = p_strdup_printf(file->pool, "%s/%s", path,
                                      guid_128_to_string(guid));
  } else
    file->file.path = p_strdup(file->pool, path);

  file->key = (char *)keyFor(fs, file->pool, file->file.path);
}

static void fs_s3_file_deinit(struct fs_file *_file) {

  struct s3_fs_file *file = container_of(_file, struct s3_fs_file, file);

  i_assert(_file->output == NULL);

  fs_file_free(_file);
  pool_unref(&file->pool);
}

/** Size and time from an answer's headers. */
static void learnHead(struct s3_fs_file *file, fetch_answer_t *answer) {

  /* one header at a time: header() answers in a buffer the next call reuses */
  const char *length = answer->header("content-length");
  const char *modified;
  struct tm tm;

  file->known = TRUE;
  file->missing = FALSE;
  file->size = length[0] != '\0' ? (uoff_t)strtoull(length, NULL, 10) : 0;

  modified = answer->header("last-modified");
  i_zero(&tm);
  if (modified[0] != '\0' &&
      strptime(modified, "%a, %d %b %Y %H:%M:%S GMT", &tm) != NULL)
    file->mtime = timegm(&tm);
}

/** Percent-escapes undone, in place. */
static void unescape(char *value) {

  char *out = value;

  for (const char *in = value; *in; ++in) {

    if (in[0] == '%' && isxdigit((unsigned char)in[1]) &&
        isxdigit((unsigned char)in[2])) {
      char hex[3] = {in[1], in[2], '\0'};
      *out++ = (char)strtol(hex, NULL, 16);
      in += 2;
      continue;
    }

    *out++ = *in;
  }

  *out = '\0';
}

static void keepMeta(void *with, const char *name, const char *value) {

  struct fs_file *file = with;
  char *copy = t_strdup_noconst(value);
  struct fs_metadata *md;

  unescape(copy);

  md = array_append_space(&file->metadata);
  md->key = p_strdup(file->metadata_pool, name);
  md->value = p_strdup(file->metadata_pool, copy);
}

/** The object's metadata, replacing whatever was loaded before. */
static void learnMeta(struct s3_fs_file *file, fetch_answer_t *answer) {

  fs_metadata_init_or_clear(&file->file);
  meta_s3EachMeta(answer, keepMeta, &file->file);
}

/** HEAD, once per file: 0 when there is an object, -1 with the error set. */
static int lookup(struct s3_fs_file *file) {

  struct s3_fs *fs = container_of(file->file.fs, struct s3_fs, fs);

  if (file->known)
    return file->missing ? -1 : 0;

  s3Op_t op = {.store = &fs->store, .method = "HEAD", .key = file->key};
  fetch_answer_t answer = runOp(&op);

  defer answer.release();

  if (answer.status == 404) {
    file->known = TRUE;
    file->missing = TRUE;
    fs_set_error(file->file.event, ENOENT, "S3 object %s does not exist",
                 file->key);
    return -1;
  }

  if (!answer.ok) {
    failedOp(file->file.event, "HEAD", file->key, &answer);
    return -1;
  }

  learnHead(file, &answer);
  learnMeta(file, &answer);
  return 0;
}

static bool fs_s3_prefetch(struct fs_file *_file ATTR_UNUSED,
                           uoff_t length ATTR_UNUSED) {
  /* nothing is fetched ahead; the read does the work */
  return TRUE;
}

static void freeBody(char *body) { free(body); }

static struct istream *fs_s3_read_stream(struct fs_file *_file,
                                         size_t max_buffer_size ATTR_UNUSED) {

  struct s3_fs_file *file = container_of(_file, struct s3_fs_file, file);
  struct s3_fs *fs = container_of(_file->fs, struct s3_fs, fs);
  struct istream *input;
  s3Op_t op = {.store = &fs->store, .method = "GET", .key = file->key};
  fetch_answer_t answer = runOp(&op);

  defer answer.release();

  if (!answer.ok) {

    if (answer.status == 404) {
      file->known = TRUE;
      file->missing = TRUE;
      fs_set_error(_file->event, ENOENT, "S3 object %s does not exist",
                   file->key);
    } else
      failedOp(_file->event, "GET", file->key, &answer);

    input = i_stream_create_error_str(errno, "%s", fs_file_last_error(_file));
    i_stream_set_name(input, file->key);
    return input;
  }

  learnHead(file, &answer);
  learnMeta(file, &answer);

  /* the body is handed over rather than copied, and freed with the stream */
  input = i_stream_create_from_data(answer.body ?: "", answer.length);

  if (answer.body != NULL)
    i_stream_add_destroy_callback(input, freeBody, answer.body);

  answer.body = NULL;

  i_stream_set_name(input, file->key);
  return input;
}

static void fs_s3_write_stream(struct fs_file *_file) {

  struct s3_fs_file *file = container_of(_file, struct s3_fs_file, file);

  i_assert(_file->output == NULL);

  file->writeBuffer = buffer_create_dynamic(file->pool, 1024);
  _file->output = o_stream_create_buffer(file->writeBuffer);
  o_stream_set_name(_file->output, file->key);
}

/** FS_METADATA_WRITE_FNAME: the name is decided only when the write ends. */
static void renameIfAsked(struct s3_fs_file *file) {

  struct s3_fs *fs = container_of(file->file.fs, struct s3_fs, fs);
  const char *name =
      fs_metadata_find(&file->file.metadata, FS_METADATA_WRITE_FNAME);

  if (name == NULL)
    return;

  file->file.path = p_strdup(file->pool, name);
  file->key = (char *)keyFor(fs, file->pool, name);
}

static int fs_s3_write_stream_finish(struct fs_file *_file, bool success) {

  struct s3_fs_file *file = container_of(_file, struct s3_fs_file, file);
  struct s3_fs *fs = container_of(_file->fs, struct s3_fs, fs);

  o_stream_destroy(&_file->output);

  if (!success)
    return -1;

  renameIfAsked(file);

  s3Op_t op = {.store = &fs->store,
               .method = "PUT",
               .key = file->key,
               .body = file->writeBuffer->data,
               .length = file->writeBuffer->used,
               .metadata = &_file->metadata};
  fetch_answer_t answer = runOp(&op);

  defer answer.release();

  if (!answer.ok) {
    failedOp(_file->event, "PUT", file->key, &answer);
    return -1;
  }

  file->known = TRUE;
  file->missing = FALSE;
  file->size = file->writeBuffer->used;
  file->mtime = time(NULL);
  return 1;
}

static int fs_s3_get_metadata(struct fs_file *_file,
                              enum fs_get_metadata_flags flags,
                              const ARRAY_TYPE(fs_metadata) **metadata_r) {

  struct s3_fs_file *file = container_of(_file, struct s3_fs_file, file);

  if ((flags & FS_GET_METADATA_FLAG_LOADED_ONLY) == 0 && lookup(file) < 0)
    return -1;

  fs_metadata_init(_file);
  *metadata_r = &_file->metadata;
  return 0;
}

static int fs_s3_exists(struct fs_file *_file) {

  struct s3_fs_file *file = container_of(_file, struct s3_fs_file, file);

  if (lookup(file) == 0)
    return 1;

  return file->missing ? 0 : -1;
}

static int fs_s3_stat(struct fs_file *_file, struct stat *st_r) {

  struct s3_fs_file *file = container_of(_file, struct s3_fs_file, file);

  i_zero(st_r);

  if (lookup(file) < 0)
    return -1;

  st_r->st_mode = 0600 | S_IFREG;
  st_r->st_size = (off_t)file->size;
  st_r->st_mtime = file->mtime;
  st_r->st_nlink = 1;
  return 0;
}

static int fs_s3_copy(struct fs_file *_src, struct fs_file *_dest) {

  struct s3_fs_file *src = container_of(_src, struct s3_fs_file, file);
  struct s3_fs_file *dest = container_of(_dest, struct s3_fs_file, file);
  struct s3_fs *fs = container_of(_dest->fs, struct s3_fs, fs);
  /* metadata set on the destination replaces the source's; else it is kept */
  s3Op_t op = {.store = &fs->store,
               .method = "PUT",
               .key = dest->key,
               .copyFrom = src->key,
               .metadata = _dest->metadata_changed ? &_dest->metadata : NULL};
  fetch_answer_t answer = runOp(&op);

  defer answer.release();

  if (!answer.ok) {
    failedOp(_dest->event, "COPY", src->key, &answer);
    return -1;
  }

  dest->known = FALSE;
  return 0;
}

static int fs_s3_rename(struct fs_file *_src, struct fs_file *_dest) {

  struct s3_fs_file *src = container_of(_src, struct s3_fs_file, file);
  struct s3_fs *fs = container_of(_src->fs, struct s3_fs, fs);

  if (fs_s3_copy(_src, _dest) < 0)
    return -1;

  s3Op_t op = {.store = &fs->store, .method = "DELETE", .key = src->key};
  fetch_answer_t answer = runOp(&op);

  defer answer.release();

  src->known = FALSE;

  if (!answer.ok && answer.status != 404) {
    failedOp(_src->event, "DELETE", src->key, &answer);
    return -1;
  }

  return 0;
}

static int fs_s3_delete(struct fs_file *_file) {

  struct s3_fs_file *file = container_of(_file, struct s3_fs_file, file);
  struct s3_fs *fs = container_of(_file->fs, struct s3_fs, fs);
  s3Op_t op = {.store = &fs->store, .method = "DELETE", .key = file->key};
  fetch_answer_t answer = runOp(&op);

  defer answer.release();

  file->known = TRUE;
  file->missing = TRUE;

  /* S3 answers 204 for a key that was never there; so does this */
  if (!answer.ok && answer.status != 404) {
    failedOp(_file->event, "DELETE", file->key, &answer);
    return -1;
  }

  return 0;
}

/* ---------------------------------------------------------- listing */

typedef struct {
  s3_t *store;
  const char *prefix;
  bool dirs;
  pool_t pool;
  ARRAY_TYPE(const_string) *names;
  int status;
  char why[160];
} s3ListOp_t;

/** Every page, one after the other: lib-fs wants the whole listing. */
static void *s3ListAll(void *raw) {

  s3ListOp_t *op = raw;
  /* S3's keys are at most 1024 bytes */
  char after[1025] = "";
  size_t skip = strlen(op->prefix);

  for (;;) {

    s3_page_t page = op->store->list(op->prefix, "/", after[0] ? after : NULL);

    defer page.release();

    if (!page.ok) {
      text_t why = TEXT`${page.why}`;
      why.into(op->why, sizeof op->why);
      op->status = page.failed ? -1 : page.status;
      return NULL;
    }

    if (op->dirs) {
      for (size_t at = 0; at < page.prefixCount; ++at) {

        const char *name = page.prefixes[at] + skip;
        size_t length = strlen(name);
        const char *kept;

        if (length > 0 && name[length - 1] == '/')
          --length;

        kept = p_strndup(op->pool, name, length);
        array_push_back(op->names, &kept);
      }
    } else {
      for (size_t at = 0; at < page.count; ++at) {

        const char *kept = p_strdup(op->pool, page.objects[at].key + skip);

        if (*kept != '\0')
          array_push_back(op->names, &kept);
      }
    }

    if (!page.truncated || page.next == NULL)
      break;

    text_t next = TEXT`${page.next}`;
    next.into(after, sizeof after);
  }

  op->status = 200;
  return NULL;
}

static struct fs_iter *fs_s3_iter_alloc(void) {

  /* i_new: fs_iter_deinit frees the struct itself, after our deinit */
  struct s3_fs_iter *iter = i_new(struct s3_fs_iter, 1);

  iter->pool = pool_alloconly_create("fs s3 iter", 1024);
  return &iter->iter;
}

static void fs_s3_iter_init(struct fs_iter *_iter, const char *path,
                            enum fs_iter_flags flags) {

  struct s3_fs_iter *iter = container_of(_iter, struct s3_fs_iter, iter);
  struct s3_fs *fs = container_of(_iter->fs, struct s3_fs, fs);
  const char *prefix = p_strconcat(iter->pool, fs->prefix, path, NULL);

  /* a directory is everything below "<path>/" */
  if (*prefix != '\0' && prefix[strlen(prefix) - 1] != '/')
    prefix = p_strconcat(iter->pool, prefix, "/", NULL);

  p_array_init(&iter->names, iter->pool, 32);

  s3ListOp_t op = {.store = &fs->store,
                   .prefix = prefix,
                   .dirs = (flags & FS_ITER_FLAG_DIRS) != 0,
                   .pool = iter->pool,
                   .names = &iter->names};

  dms3Run(s3ListAll, &op, "LIST");

  if (op.status != 200) {
    iter->failed = TRUE;
    fs_set_error(_iter->event, EIO, "S3 LIST %s: %d %s", prefix, op.status,
                 op.why);
  }
}

static const char *fs_s3_iter_next(struct fs_iter *_iter) {

  struct s3_fs_iter *iter = container_of(_iter, struct s3_fs_iter, iter);

  if (iter->failed || iter->at >= array_count(&iter->names))
    return NULL;

  return array_idx_elem(&iter->names, iter->at++);
}

static int fs_s3_iter_deinit(struct fs_iter *_iter) {

  struct s3_fs_iter *iter = container_of(_iter, struct s3_fs_iter, iter);
  int result = iter->failed ? -1 : 0;

  pool_unref(&iter->pool);
  return result;
}

/* ------------------------------------------------------------ module */

const struct fs fs_class_s3 = {
    .name = "s3",
    .v =
        {
            .alloc = fs_s3_alloc,
            .init = fs_s3_fs_init,
            .deinit = NULL,
            .free = fs_s3_free,
            .get_properties = fs_s3_get_properties,
            .file_alloc = fs_s3_file_alloc,
            .file_init = fs_s3_file_init,
            .file_deinit = fs_s3_file_deinit,
            .file_close = NULL,
            .get_path = NULL,
            .set_async_callback = NULL,
            .wait_async = NULL,
            .set_metadata = fs_default_set_metadata,
            .get_metadata = fs_s3_get_metadata,
            .prefetch = fs_s3_prefetch,
            .read = NULL,
            .read_stream = fs_s3_read_stream,
            .write = NULL,
            .write_stream = fs_s3_write_stream,
            .write_stream_finish = fs_s3_write_stream_finish,
            .lock = NULL,
            .unlock = NULL,
            .exists = fs_s3_exists,
            .stat = fs_s3_stat,
            .copy = fs_s3_copy,
            .rename = fs_s3_rename,
            .delete_file = fs_s3_delete,
            .iter_alloc = fs_s3_iter_alloc,
            .iter_init = fs_s3_iter_init,
            .iter_next = fs_s3_iter_next,
            .iter_deinit = fs_s3_iter_deinit,
            .switch_ioloop = NULL,
            .get_nlinks = NULL,
        },
};

void fs_s3_init(struct module *module ATTR_UNUSED) {}

void fs_s3_deinit(void) { meta_fetchDone(); }
