/**
 * dict s3box: a Dovecot dict in the s3box database.
 *
 * Whatever Dovecot keeps in a dict - IMAP METADATA (mail_attribute), the ACL
 * sharing map (acl_sharing_map), last-login, quota - is then the same on
 * every host, with nothing to run beside the database s3box uses already.
 *
 *   mail_attribute {
 *     dict s3box {
 *     }
 *   }
 *
 * priv/ keys belong to the user the dict is used for, shared/ keys to
 * nobody. Changes wait in memory until the commit and go in one database
 * transaction; an increment of a key that is not there reports NOTFOUND,
 * as Dovecot expects.
 */
#include "lib.h"
#include "array.h"
#include "dict-private.h"
#include "dict-transaction-memory.h"

#include "s3box-db.h"
#include "s3box-storage.h"

struct s3box_dict_iterate_context {
  struct dict_iterate_context ctx;
  pool_t pool;
  PGresult *rows;
  int row;
  size_t path_len;
  enum dict_iterate_flags flags;
  const char *values[2];
  const char *error;
};

static const char *owner_of(const char *username, const char *key) {

  if (str_begins_with(key, DICT_PATH_PRIVATE))
    return username != NULL ? username : "";
  return "";
}

static int s3box_dict_init(const struct dict *driver,
                           struct event *event ATTR_UNUSED,
                           struct dict **dict_r,
                           const char **error_r ATTR_UNUSED) {

  struct dict *dict = i_new(struct dict, 1);

  /* the connection is the storage's: s3box_db, set where s3box is */
  *dict = *driver;
  *dict_r = dict;
  return 0;
}

static void s3box_dict_deinit(struct dict *dict) { i_free(dict); }

static int s3box_dict_lookup(struct dict *dict ATTR_UNUSED,
                             const struct dict_op_settings *set, pool_t pool,
                             const char *key, const char *const **values_r,
                             const char **error_r) {

  s3boxDbError_t error;
  PGresult *rows = s3boxDbDictGet(owner_of(set->username, key), key, &error);
  const char **values;

  if (rows == NULL) {
    *error_r = t_strdup_printf("s3box dict: %s", error.why);
    return -1;
  }

  if (PQntuples(rows) == 0) {
    PQclear(rows);
    return 0;
  }

  values = p_new(pool, const char *, 2);
  values[0] = p_strdup(pool, PQgetvalue(rows, 0, 0));
  *values_r = values;
  PQclear(rows);
  return 1;
}

static struct dict_iterate_context *
s3box_dict_iterate_init(struct dict *dict,
                        const struct dict_op_settings *set,
                        const char *path, enum dict_iterate_flags flags) {

  pool_t pool = pool_alloconly_create("s3box dict iterate", 256);
  struct s3box_dict_iterate_context *ctx =
      p_new(pool, struct s3box_dict_iterate_context, 1);
  s3boxDbError_t error;

  ctx->ctx.dict = dict;
  ctx->pool = pool;
  ctx->flags = flags;
  ctx->path_len = strlen(path);
  ctx->rows = s3boxDbDictIter(owner_of(set->username, path), path, &error);

  if (ctx->rows == NULL)
    ctx->error = p_strdup_printf(pool, "s3box dict: %s", error.why);

  return &ctx->ctx;
}

static bool s3box_dict_iterate(struct dict_iterate_context *_ctx,
                               const char **key_r,
                               const char *const **values_r) {

  struct s3box_dict_iterate_context *ctx =
      container_of(_ctx, struct s3box_dict_iterate_context, ctx);

  if (ctx->rows == NULL)
    return FALSE;

  while (ctx->row < PQntuples(ctx->rows)) {

    const char *key = PQgetvalue(ctx->rows, ctx->row, 0);
    const char *value = PQgetvalue(ctx->rows, ctx->row, 1);

    ctx->row++;

    if ((ctx->flags & DICT_ITERATE_FLAG_RECURSE) != 0) {
      /* everything below */
    } else if ((ctx->flags & DICT_ITERATE_FLAG_EXACT_KEY) != 0) {
      if (key[ctx->path_len] != '\0')
        continue;
    } else if (strchr(key + ctx->path_len, '/') != NULL) {
      continue;
    }

    *key_r = key;
    ctx->values[0] = value;
    ctx->values[1] = NULL;
    *values_r = ctx->values;
    return TRUE;
  }

  return FALSE;
}

static int s3box_dict_iterate_deinit(struct dict_iterate_context *_ctx,
                                     const char **error_r) {

  struct s3box_dict_iterate_context *ctx =
      container_of(_ctx, struct s3box_dict_iterate_context, ctx);
  int ret = ctx->error != NULL ? -1 : 0;

  *error_r = t_strdup(ctx->error);

  if (ctx->rows != NULL)
    PQclear(ctx->rows);

  pool_unref(&ctx->pool);
  return ret;
}

static struct dict_transaction_context *
s3box_dict_transaction_init(struct dict *dict) {

  pool_t pool = pool_alloconly_create("s3box dict transaction", 1024);
  struct dict_transaction_memory_context *ctx =
      p_new(pool, struct dict_transaction_memory_context, 1);

  dict_transaction_memory_init(ctx, dict, pool);
  return &ctx->ctx;
}

static void
s3box_dict_transaction_commit(struct dict_transaction_context *_ctx,
                              bool async ATTR_UNUSED,
                              dict_transaction_commit_callback_t *callback,
                              void *context) {

  struct dict_transaction_memory_context *ctx =
      container_of(_ctx, struct dict_transaction_memory_context, ctx);
  const struct dict_transaction_memory_change *change;
  ARRAY(s3boxDbDictChange_t) changes;
  struct dict_commit_result result;
  s3boxDbError_t error;
  int ret;

  i_zero(&result);
  t_array_init(&changes, array_count(&ctx->changes) + 1);

  array_foreach(&ctx->changes, change) {

    s3boxDbDictChange_t *out = array_append_space(&changes);

    out->owner = owner_of(_ctx->set.username, change->key);
    out->key = change->key;

    switch (change->type) {
    case DICT_CHANGE_TYPE_SET:
      out->kind = S3BOX_DICT_SET;
      out->value = change->value.str;
      break;
    case DICT_CHANGE_TYPE_UNSET:
      out->kind = S3BOX_DICT_UNSET;
      break;
    case DICT_CHANGE_TYPE_INC:
      out->kind = S3BOX_DICT_INC;
      out->diff = change->value.diff;
      break;
    }
  }

  if (array_count(&changes) == 0) {
    result.ret = DICT_COMMIT_RET_OK;
  } else {
    ret = s3boxDbDictApply(array_front(&changes), array_count(&changes),
                           &error);
    if (ret < 0) {
      result.ret = DICT_COMMIT_RET_FAILED;
      result.error = t_strdup_printf("s3box dict: %s", error.why);
    } else {
      result.ret = ret == 0 ? DICT_COMMIT_RET_NOTFOUND : DICT_COMMIT_RET_OK;
    }
  }

  pool_unref(&ctx->pool);
  callback(&result, context);
}

struct dict dict_driver_s3box = {
    .name = "s3box",
    .v =
        {
            .init = s3box_dict_init,
            .deinit = s3box_dict_deinit,
            .lookup = s3box_dict_lookup,
            .iterate_init = s3box_dict_iterate_init,
            .iterate = s3box_dict_iterate,
            .iterate_deinit = s3box_dict_iterate_deinit,
            .transaction_init = s3box_dict_transaction_init,
            .transaction_commit = s3box_dict_transaction_commit,
            .transaction_rollback = dict_transaction_memory_rollback,
            .set = dict_transaction_memory_set,
            .unset = dict_transaction_memory_unset,
            .atomic_inc = dict_transaction_memory_atomic_inc,
        },
};
