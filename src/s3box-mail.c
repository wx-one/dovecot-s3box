/**
 * A message of an s3box mailbox: everything index-mail knows from the index
 * and its cache, and the rest from the record the sync wrote - the object's
 * guid, its size and its two dates - and the object itself.
 */
#include "lib.h"
#include "istream.h"
#include "index-mail.h"

#include <errno.h>

#include "s3box-storage.h"

struct s3box_mail {
  struct index_mail imail;
  struct fs_file *file;
};

#define S3BOX_MAIL(s) container_of(s, struct s3box_mail, imail.mail.mail)

struct mail *s3box_mail_alloc(struct mailbox_transaction_context *t,
                              enum mail_fetch_field wanted_fields,
                              struct mailbox_header_lookup_ctx *wanted_headers) {

  pool_t pool = pool_alloconly_create("mail", 2048);
  struct s3box_mail *mail = p_new(pool, struct s3box_mail, 1);

  index_mail_init(&mail->imail, t, wanted_fields, wanted_headers, pool, NULL);
  return &mail->imail.mail.mail;
}

static void s3box_mail_close(struct mail *_mail) {

  struct s3box_mail *mail = S3BOX_MAIL(_mail);

  /* the stream first: it reads from the file */
  index_mail_close(_mail);

  if (mail->file != NULL)
    fs_file_deinit(&mail->file);
}

/** The record the sync wrote, or FALSE when this message has none. */
static bool record_of(struct mail *_mail, struct s3box_index_record *rec) {

  struct s3box_mailbox *mbox = S3BOX_MAILBOX(_mail->box);
  const void *data;
  bool expunged;

  /* being saved: no record before the commit, but it is known already */
  if (_mail->saving)
    return s3box_save_record(_mail->transaction, rec);

  mail_index_lookup_ext(_mail->transaction->view, _mail->seq,
                        mbox->rec_ext_id, &data, &expunged);

  if (data == NULL)
    return FALSE;

  memcpy(rec, data, sizeof(*rec));
  return !guid_128_is_empty(rec->guid);
}

bool s3box_mail_record(struct mail *mail, struct s3box_index_record *rec);
bool s3box_mail_record(struct mail *mail, struct s3box_index_record *rec) {
  return record_of(mail, rec);
}

static int no_record(struct mail *_mail) {

  mail_set_critical(_mail, "s3box: the index has no object for uid %u",
                    _mail->uid);
  return -1;
}

static int s3box_mail_get_stream(struct mail *_mail, bool get_body ATTR_UNUSED,
                                 struct message_size *hdr_size,
                                 struct message_size *body_size,
                                 struct istream **stream_r) {

  struct s3box_mail *mail = S3BOX_MAIL(_mail);
  struct mail_private *pmail = &mail->imail.mail;
  struct index_mail_data *data = &mail->imail.data;
  struct s3box_mailbox *mbox = S3BOX_MAILBOX(_mail->box);
  struct s3box_index_record rec;
  struct istream *input;

  if (data->stream == NULL) {

    if (!mail_stream_access_start(_mail))
      return -1;

    if (!record_of(_mail, &rec))
      return no_record(_mail);

    if (mail->file != NULL)
      fs_file_deinit(&mail->file);

    mail->file = fs_file_init(mbox->storage->blob_fs,
                              s3box_blob_path(rec.guid),
                              FS_OPEN_MODE_READONLY);
    input = fs_read_stream(mail->file, IO_BLOCK_SIZE);

    /* the object went with an expunge on another host */
    if (i_stream_read(input) == -1 && input->stream_errno != 0) {

      if (input->stream_errno == ENOENT)
        mail_set_expunged(_mail);
      else
        mail_set_critical(_mail, "s3box: reading %s: %s",
                          s3box_blob_path(rec.guid),
                          i_stream_get_error(input));
      i_stream_unref(&input);
      return -1;
    }

    /* a stream of the mail's own: the file holds a reference to the one it
       gave, and a mail closes only a stream nothing else holds (dbox does
       the same) */
    {
      struct istream *raw = input;
      input = i_stream_create_limit(raw, UOFF_T_MAX);
      i_stream_unref(&raw);
    }

    if (pmail->v.istream_opened != NULL &&
        pmail->v.istream_opened(_mail, &input) < 0) {
      i_stream_unref(&input);
      return -1;
    }

    data->stream = input;
    index_mail_set_read_buffer_size(_mail, input);
  }

  return index_mail_init_stream(&mail->imail, hdr_size, body_size, stream_r);
}

static int s3box_mail_get_physical_size(struct mail *_mail, uoff_t *size_r) {

  struct index_mail *imail = INDEX_MAIL(_mail);
  struct index_mail_data *data = &imail->data;
  struct s3box_index_record rec;

  if (index_mail_get_physical_size(_mail, size_r) == 0)
    return 0;

  if (!record_of(_mail, &rec))
    return no_record(_mail);

  data->physical_size = rec.size;
  *size_r = rec.size;
  return 0;
}

static int s3box_mail_get_received_date(struct mail *_mail, time_t *date_r) {

  struct index_mail *imail = INDEX_MAIL(_mail);
  struct index_mail_data *data = &imail->data;
  struct s3box_index_record rec;

  if (index_mail_get_received_date(_mail, date_r) == 0)
    return 0;

  if (!record_of(_mail, &rec))
    return no_record(_mail);

  data->received_date = (time_t)rec.received_date;
  *date_r = data->received_date;
  return 0;
}

static int s3box_mail_get_save_date(struct mail *_mail, time_t *date_r) {

  struct index_mail *imail = INDEX_MAIL(_mail);
  struct index_mail_data *data = &imail->data;
  struct s3box_index_record rec;

  if (index_mail_get_save_date(_mail, date_r) > 0)
    return 1;

  if (!record_of(_mail, &rec))
    return no_record(_mail);

  data->save_date = (time_t)rec.save_date;
  *date_r = data->save_date;
  return 1;
}

static int s3box_mail_get_special(struct mail *_mail,
                                  enum mail_fetch_field field,
                                  const char **value_r) {

  struct index_mail *imail = INDEX_MAIL(_mail);
  struct s3box_index_record rec;

  if (field == MAIL_FETCH_GUID) {
    if (!record_of(_mail, &rec))
      return no_record(_mail);
    *value_r = p_strdup(imail->mail.data_pool,
                        guid_128_to_string(rec.guid));
    return 0;
  }

  return index_mail_get_special(_mail, field, value_r);
}

struct mail_vfuncs s3box_mail_vfuncs = {
    s3box_mail_close,
    index_mail_free,
    index_mail_set_seq,
    index_mail_set_uid,
    index_mail_set_uid_cache_updates,
    index_mail_prefetch,
    index_mail_precache,
    index_mail_add_temp_wanted_fields,

    index_mail_get_flags,
    index_mail_get_keywords,
    index_mail_get_keyword_indexes,
    index_mail_get_modseq,
    index_mail_get_pvt_modseq,
    index_mail_get_parts,
    index_mail_get_date,
    s3box_mail_get_received_date,
    s3box_mail_get_save_date,
    index_mail_get_virtual_size,
    s3box_mail_get_physical_size,
    index_mail_get_first_header,
    index_mail_get_headers,
    index_mail_get_header_stream,
    s3box_mail_get_stream,
    index_mail_get_binary_stream,
    s3box_mail_get_special,
    index_mail_get_backend_mail,
    index_mail_update_flags,
    index_mail_update_keywords,
    index_mail_update_modseq,
    index_mail_update_pvt_modseq,
    NULL,
    index_mail_expunge,
    index_mail_set_cache_corrupted,
    index_mail_opened,
};
