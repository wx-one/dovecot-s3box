/**
 * Saving and copying into an s3box mailbox.
 *
 * A message is written to its object while it is saved, under a guid made
 * for it. Its row - and with that its uid - comes only at commit, for every
 * message of the transaction at once and in one database transaction, so
 * two hosts saving into one mailbox at once get uids that do not collide and
 * a transaction lands whole or not at all.
 *
 * The index is not written here: the messages are appended to the
 * transaction only for the time of the save, because plugins want a mail to
 * look at, and expunged again before it commits (imapc does the same, for
 * the same reason). They arrive in the index with the next sync, like those
 * another host saved.
 *
 * A copy within s3box is a row pointing at the same object: nothing is read
 * or written in the object store.
 */
#include "lib.h"
#include "array.h"
#include "seq-range-array.h"
#include "ioloop.h"
#include "istream.h"
#include "ostream.h"
#include "str.h"
#include "index-mail.h"
#include "mail-copy.h"

#include <errno.h>

#include "s3box-storage.h"

bool s3box_mail_record(struct mail *mail, struct s3box_index_record *rec);

/* messages per database transaction of a save */
#define S3BOX_APPEND_ROWS 1000

struct s3box_saved {
  s3boxDbNew_t row;
  guid_128_t guid;
};

struct s3box_save_context {
  struct mail_save_context ctx;
  struct s3box_mailbox *mbox;
  struct mail_index_transaction *trans;

  pool_t pool;
  ARRAY(struct s3box_saved) saved;
  unsigned int appended; /* temporary appends to take back at commit */

  /* the message saved or copied last, as its record will be: for whoever
     asks its mail before it has one (quota reads it to count) */
  struct s3box_index_record last;
  bool has_last;

  /* the message being saved */
  struct fs_file *file;
  struct istream *input;
  guid_128_t guid;

  bool failed : 1;
  bool finished : 1;
};

#define S3BOX_SAVECTX(s) container_of(s, struct s3box_save_context, ctx)

struct mail_save_context *
s3box_save_alloc(struct mailbox_transaction_context *t) {

  struct s3box_save_context *ctx;

  if (t->save_ctx != NULL) {
    ctx = S3BOX_SAVECTX(t->save_ctx);
    ctx->failed = FALSE;
    ctx->finished = FALSE;
    return &ctx->ctx;
  }

  ctx = i_new(struct s3box_save_context, 1);
  ctx->ctx.transaction = t;
  ctx->mbox = S3BOX_MAILBOX(t->box);
  ctx->trans = t->itrans;
  ctx->pool = pool_alloconly_create("s3box save", 1024);
  p_array_init(&ctx->saved, ctx->pool, 16);
  t->save_ctx = &ctx->ctx;
  return t->save_ctx;
}

/** The message, appended for as long as the save lasts. */
static void append_for_now(struct s3box_save_context *ctx) {

  struct mail *mail = ctx->ctx.dest_mail;
  struct index_mail *imail = INDEX_MAIL(mail);
  uint32_t seq;

  mail_index_append(ctx->trans, 0, &seq);
  mail_set_seq_saving(mail, seq);
  imail->data.no_caching = TRUE;
  imail->data.forced_no_caching = TRUE;
  ctx->appended++;
}

static const char *keyword_names(struct s3box_save_context *ctx) {

  struct mail_save_data *mdata = &ctx->ctx.data;
  const ARRAY_TYPE(keywords) *all =
      mail_index_get_keywords(ctx->mbox->box.index);
  string_t *names = str_new(ctx->pool, 32);

  if (mdata->keywords == NULL)
    return "";

  for (unsigned int i = 0; i < mdata->keywords->count; i++) {
    if (str_len(names) > 0)
      str_append_c(names, ' ');
    str_append(names, array_idx_elem(all, mdata->keywords->idx[i]));
  }

  return str_c(names);
}

static void remember(struct s3box_save_context *ctx, const guid_128_t guid,
                     uoff_t size, bool copy) {

  struct mail_save_data *mdata = &ctx->ctx.data;
  struct s3box_saved *saved = array_append_space(&ctx->saved);

  i_zero(&ctx->last);
  memcpy(ctx->last.guid, guid, sizeof(ctx->last.guid));
  ctx->last.size = size;
  ctx->last.received_date = (uint32_t)saved->row.receivedAt;
  ctx->last.save_date = (uint32_t)saved->row.savedAt;
  ctx->has_last = TRUE;

  memcpy(saved->guid, guid, sizeof(saved->guid));
  i_snprintf(saved->row.guid, sizeof(saved->row.guid), "%s",
             guid_128_to_string(guid));
  saved->row.flags = mdata->flags & MAIL_FLAGS_NONRECENT;
  saved->row.keywords = keyword_names(ctx);
  saved->row.receivedAt = mdata->received_date != (time_t)-1
                              ? mdata->received_date
                              : ioloop_time;
  saved->row.savedAt =
      mdata->save_date != (time_t)-1 ? mdata->save_date : ioloop_time;
  saved->row.size = (int64_t)size;
  saved->row.copy = copy;
  saved->row.uid = mdata->uid;
}

bool s3box_save_record(struct mailbox_transaction_context *t,
                       struct s3box_index_record *rec) {

  struct s3box_save_context *ctx;

  if (t->save_ctx == NULL)
    return FALSE;

  ctx = S3BOX_SAVECTX(t->save_ctx);
  *rec = ctx->last;
  return ctx->has_last;
}

int s3box_save_begin(struct mail_save_context *_ctx, struct istream *input) {

  struct s3box_save_context *ctx = S3BOX_SAVECTX(_ctx);
  struct mail_save_data *mdata = &_ctx->data;

  append_for_now(ctx);
  ctx->has_last = FALSE;

  /* always one of its own: the guid is the object's name, and a guid the
     caller brings is not known to be unique - mbox gives every message
     without one the md5 of nothing, and fifty messages were one object;
     and random, for Dovecot's own is only unique on one host */
  s3box_guid_new(ctx->guid);

  if (mdata->received_date == (time_t)-1)
    mdata->received_date = ioloop_time;

  ctx->file = fs_file_init(ctx->mbox->storage->blob_fs,
                           s3box_blob_path(ctx->guid), FS_OPEN_MODE_REPLACE);
  mdata->output = fs_write_stream(ctx->file);
  /* as it came, like sdbox: what is fetched is what was saved */
  ctx->input = input;
  i_stream_ref(input);
  return 0;
}

int s3box_save_continue(struct mail_save_context *_ctx) {

  struct s3box_save_context *ctx = S3BOX_SAVECTX(_ctx);

  if (ctx->failed)
    return -1;

  if (index_storage_save_continue(_ctx, ctx->input, NULL) < 0) {
    ctx->failed = TRUE;
    return -1;
  }

  return 0;
}

int s3box_save_finish(struct mail_save_context *_ctx) {

  struct s3box_save_context *ctx = S3BOX_SAVECTX(_ctx);
  struct mail_save_data *mdata = &_ctx->data;
  struct index_mail *imail = INDEX_MAIL(_ctx->dest_mail);
  uoff_t size = 0;

  ctx->finished = TRUE;

  if (mdata->output != NULL) {

    size = mdata->output->offset;

    if (!ctx->failed) {
      /* the object is uploaded here, whole */
      if (fs_write_stream_finish(ctx->file, &mdata->output) < 0) {
        mail_set_critical(_ctx->dest_mail, "s3box: writing %s: %s",
                          s3box_blob_path(ctx->guid),
                          fs_file_last_error(ctx->file));
        ctx->failed = TRUE;
      }
    } else {
      fs_write_stream_abort_error(ctx->file, &mdata->output, "save failed");
    }
  }

  if (!ctx->failed) {
    remember(ctx, ctx->guid, size, FALSE);
    /* what plugins ask the saved mail before it has a record (quota) */
    imail->data.physical_size = size;
    imail->data.received_date = mdata->received_date;
  }

  if (ctx->file != NULL)
    fs_file_deinit(&ctx->file);
  i_stream_unref(&ctx->input);

  index_save_context_free(_ctx);
  return ctx->failed ? -1 : 0;
}

void s3box_save_cancel(struct mail_save_context *_ctx) {

  struct s3box_save_context *ctx = S3BOX_SAVECTX(_ctx);

  ctx->failed = TRUE;
  (void)s3box_save_finish(_ctx);
}

int s3box_copy(struct mail_save_context *_ctx, struct mail *mail) {

  struct s3box_save_context *ctx = S3BOX_SAVECTX(_ctx);
  struct s3box_index_record rec;
  struct mail_save_data *mdata = &_ctx->data;

  /* the same object under a second row: only from s3box, and only when
     nobody asked for a guid of its own */
  if (strcmp(mail->box->storage->name, S3BOX_STORAGE_NAME) != 0 ||
      mdata->guid != NULL || !s3box_mail_record(mail, &rec))
    return mail_storage_copy(_ctx, mail);

  ctx->finished = TRUE;
  append_for_now(ctx);

  if (mdata->received_date == (time_t)-1)
    mdata->received_date = (time_t)rec.received_date;

  remember(ctx, rec.guid, rec.size, TRUE);
  index_save_context_free(_ctx);
  return 0;
}

/** Objects of this transaction's new messages, when they will have no row. */
/** The objects this save uploaded, from the `from`th message on, deleted. */
static void delete_new_objects_from(struct s3box_save_context *ctx,
                                    unsigned int from) {

  const struct s3box_saved *saved;
  unsigned int count;

  saved = array_get(&ctx->saved, &count);

  for (unsigned int i = from; i < count; i++) T_BEGIN {

    struct fs_file *file;

    if (saved[i].row.copy)
      continue;

    file = fs_file_init(ctx->mbox->storage->blob_fs,
                        s3box_blob_path(saved[i].guid),
                        FS_OPEN_MODE_READONLY);
    if (fs_delete(file) < 0 && errno != ENOENT)
      e_error(ctx->mbox->box.event, "s3box: deleting %s failed: %s",
              s3box_blob_path(saved[i].guid), fs_file_last_error(file));
    fs_file_deinit(&file);
  } T_END;

  array_clear(&ctx->saved);
}

static void delete_new_objects(struct s3box_save_context *ctx) {
  delete_new_objects_from(ctx, 0);
}

/**
 * What a save that failed half way had committed, expunged again: its rows
 * marked, and the objects nothing else points at deleted. Should that fail
 * as well, the messages stay - all of them whole, none lost.
 */
static void undo_committed(struct s3box_save_context *ctx,
                           const ARRAY_TYPE(seq_range) *committed) {

  struct mailbox *box = &ctx->mbox->box;
  const struct seq_range *range;
  ARRAY(s3boxDbChange_t) changes;
  s3boxDbError_t error;
  PGresult *purged;

  t_array_init(&changes, 16);

  array_foreach(committed, range) {
    s3boxDbChange_t *change = array_append_space(&changes);
    change->kind = S3BOX_CHANGE_EXPUNGE;
    change->uid1 = range->seq1;
    change->uid2 = range->seq2;
  }

  if (array_count(&changes) == 0)
    return;

  if (s3boxDbPush(ctx->mbox->id_text, array_front(&changes),
                  array_count(&changes), &purged, &error) < 0) {
    e_error(box->event,
            "s3box: a save failed half way and what it had saved stays: %s",
            error.why);
    return;
  }

  s3box_delete_blobs(ctx->mbox->storage, purged);
}

int s3box_transaction_save_commit_pre(struct mail_save_context *_ctx) {

  struct s3box_save_context *ctx = S3BOX_SAVECTX(_ctx);
  struct mail_transaction_commit_changes *changes =
      _ctx->transaction->changes;
  ARRAY(s3boxDbNew_t) rows;
  ARRAY_TYPE(seq_range) committed;
  const struct s3box_saved *saved;
  s3boxDbError_t error;
  uint32_t first_uid = 0, uid_validity = 0, last_seq;

  i_assert(ctx->finished || ctx->failed);

  /* the temporary appends go: the messages come in with the next sync */
  last_seq = mail_index_view_get_messages_count(_ctx->transaction->view);
  for (unsigned int i = 0; i < ctx->appended; i++)
    mail_index_expunge(ctx->trans, last_seq - i);
  ctx->appended = 0;

  if (array_count(&ctx->saved) == 0)
    return 0;

  t_array_init(&rows, array_count(&ctx->saved));
  array_foreach(&ctx->saved, saved)
      array_push_back(&rows, &saved->row);

  /* in blocks: one transaction of thousands of rows is one CockroachDB
     keeps its locks of as ranges, slow for whatever comes next (see
     PUSH_ROWS in s3box-db.c). The uids of a block are consecutive, those of
     two blocks need not be - another host may save in between. */
  t_array_init(&committed, 4);

  for (unsigned int done = 0, total = array_count(&rows); done < total;) {

    unsigned int count = I_MIN(S3BOX_APPEND_ROWS, total - done);

    if (s3boxDbAppend(ctx->mbox->id_text, array_idx(&rows, done), count,
                      &first_uid, &uid_validity, &error) < 0) {
      s3box_set_db_error(ctx->mbox->box.storage, "saving messages", &error);
      undo_committed(ctx, &committed);
      delete_new_objects_from(ctx, done);
      return -1;
    }

    if (first_uid != 0)
      seq_range_array_add_range(&committed, first_uid,
                                first_uid + count - 1);
    else
      for (unsigned int i = 0; i < count; i++) {
        const s3boxDbNew_t *row = array_idx(&rows, done + i);
        seq_range_array_add(&committed, row->uid);
      }
    done += count;
  }

  changes->uid_validity = uid_validity;
  seq_range_array_merge(&changes->saved_uids, &committed);
  array_clear(&ctx->saved);
  return 0;
}

static void save_free(struct s3box_save_context *ctx) {

  pool_unref(&ctx->pool);
  i_free(ctx);
}

void s3box_transaction_save_commit_post(
    struct mail_save_context *_ctx,
    struct mail_index_transaction_commit_result *result ATTR_UNUSED) {

  struct s3box_save_context *ctx = S3BOX_SAVECTX(_ctx);

  _ctx->transaction = NULL; /* freed already */
  save_free(ctx);
}

void s3box_transaction_save_rollback(struct mail_save_context *_ctx) {

  struct s3box_save_context *ctx = S3BOX_SAVECTX(_ctx);

  if (!ctx->finished)
    s3box_save_cancel(_ctx);

  delete_new_objects(ctx);
  save_free(ctx);
}
