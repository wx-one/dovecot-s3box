/**
 * The s3box storage and its mailboxes. See s3box-storage.h.
 *
 * Every mailbox is a row in the database first and a local index second.
 * Creating, renaming and deleting go to the database and then to the local
 * copy; opening finds the row, makes the local copy when this host has none
 * yet, and pulls whatever changed since this host last looked.
 */
#include "lib.h"
#include "ioloop.h"
#include "str.h"
#include "randgen.h"
#include "settings.h"
#include "mail-index-modseq.h"
#include "mailbox-list-private.h"
#include "index-mail.h"
#include "fs-api.h"
#include "unlink-directory.h"
#include "mailbox-list-index.h"

#include <errno.h>
#include <sys/stat.h>

#include "s3box-settings.h"
#include "s3box-storage.h"

extern struct mailbox s3box_mailbox;

static struct event_category event_category_s3box = {
    .name = "s3box",
    .parent = &event_category_storage,
};

/* -------------------------------------------------------------- helpers */

void s3box_id_to_text(const guid_128_t id, char text[S3BOX_ID_TEXT]) {

  const char *hex = guid_128_to_string(id);

  i_snprintf(text, S3BOX_ID_TEXT, "%.8s-%.4s-%.4s-%.4s-%.12s", hex, hex + 8,
             hex + 12, hex + 16, hex + 20);
}

int s3box_id_from_text(const char *text, guid_128_t id) {

  string_t *hex = t_str_new(33);

  for (const char *at = text; *at != '\0'; ++at)
    if (*at != '-')
      str_append_c(hex, *at);

  return guid_128_from_string(str_c(hex), id);
}

void s3box_guid_new(guid_128_t guid) {
  random_fill(guid, GUID_128_SIZE);
}

const char *s3box_blob_path(const guid_128_t guid) {
  return t_strconcat("m/", guid_128_to_string(guid), NULL);
}

void s3box_delete_blobs(struct s3box_storage *storage, PGresult *purged) {

  if (purged == NULL)
    return;

  for (int row = 0; row < PQntuples(purged); ++row) T_BEGIN {

    const char *path = t_strconcat("m/", PQgetvalue(purged, row, 0), NULL);
    struct fs_file *file =
        fs_file_init(storage->blob_fs, path, FS_OPEN_MODE_READONLY);

    /* the row is gone already: an object left behind costs space, not mail */
    if (fs_delete(file) < 0 && errno != ENOENT)
      e_error(storage->storage.event,
              "s3box: deleting %s failed, the object stays: %s", path,
              fs_file_last_error(file));

    fs_file_deinit(&file);
  } T_END;

  PQclear(purged);
}

void s3box_set_db_error(struct mail_storage *storage, const char *what,
                        const s3boxDbError_t *error) {

  if (str_begins_with(error->why, "ENOENT")) {
    mail_storage_set_error(storage, MAIL_ERROR_EXPUNGED,
                           t_strdup_printf("%s: %s", what, error->why + 8));
    return;
  }

  mail_storage_set_critical(storage, "s3box: %s: %s%s%s", what, error->why,
                            error->state[0] != '\0' ? " SQLSTATE " : "",
                            error->state);
}

const char *s3box_owner(struct mail_namespace *ns) {
  /* in a shared namespace user is who looks, owner whose mail it is */
  return ns->owner != NULL ? ns->owner->username : ns->user->username;
}

static const char *user_of(struct mailbox *box) {
  return s3box_owner(box->list->ns);
}

/* -------------------------------------------------------------- storage */

static struct mail_storage *s3box_storage_alloc(void) {

  pool_t pool = pool_alloconly_create("s3box storage", 512);
  struct s3box_storage *storage = p_new(pool, struct s3box_storage, 1);

  storage->storage = s3box_storage;
  storage->storage.pool = pool;
  return &storage->storage;
}

static int s3box_storage_create(struct mail_storage *_storage,
                                struct mail_namespace *ns,
                                const char **error_r) {

  struct s3box_storage *storage = S3BOX_STORAGE(_storage);
  const struct s3box_settings *set;
  struct event *event;
  const char *error;
  int ret;

  if (settings_get(_storage->event, &s3box_setting_parser_info, 0, &set,
                   error_r) < 0)
    return -1;

  if (set->s3box_db[0] == '\0') {
    *error_r = "s3box: s3box_db is not set";
    settings_free(set);
    return -1;
  }

  s3boxDbConfigure(set->s3box_db);
  if (set->s3box_notify_dir[0] != '\0') {
    storage->notify_dir = i_strdup(set->s3box_notify_dir);
    s3box_notify_init(storage->notify_dir);
  }
  storage->snapshot_min = set->s3box_index_snapshot;
  settings_free(set);

  /* where the messages are: the fs in `s3box { fs ... }` */
  event = event_create(_storage->event);
  settings_event_add_filter_name(event, "s3box");
  ret = mailbox_list_init_fs(ns->list, event, "", &storage->blob_fs, &error);
  event_unref(&event);

  if (ret == 0) {
    *error_r = "s3box: s3box { fs_driver } is missing - the messages need "
               "somewhere to be";
    return -1;
  }

  if (ret < 0) {
    *error_r = t_strdup_printf("s3box: the message fs: %s", error);
    return -1;
  }

  return 0;
}

static void s3box_storage_destroy(struct mail_storage *_storage) {

  struct s3box_storage *storage = S3BOX_STORAGE(_storage);

  fs_deinit(&storage->blob_fs);
  i_free(storage->notify_dir);
  index_storage_destroy(_storage);
}

static struct mailbox *s3box_mailbox_alloc(struct mail_storage *storage,
                                           struct mailbox_list *list,
                                           const char *vname,
                                           enum mailbox_flags flags) {

  struct s3box_mailbox *mbox;
  struct index_mailbox_context *ibox;
  pool_t pool;

  /* the index is the cache this storage is made of */
  flags &= ENUM_NEGATE(MAILBOX_FLAG_NO_INDEX_FILES);

  pool = pool_alloconly_create("s3box mailbox", 1024 * 3);
  mbox = p_new(pool, struct s3box_mailbox, 1);
  mbox->box = s3box_mailbox;
  mbox->box.pool = pool;
  mbox->box.storage = storage;
  mbox->box.list = list;
  mbox->box.mail_vfuncs = &s3box_mail_vfuncs;

  index_storage_mailbox_alloc(&mbox->box, vname, flags, MAIL_INDEX_PREFIX);

  ibox = INDEX_STORAGE_CONTEXT(&mbox->box);
  ibox->index_flags |= MAIL_INDEX_OPEN_FLAG_NEVER_IN_MEMORY;

  mbox->storage = S3BOX_STORAGE(storage);
  return &mbox->box;
}

/* ------------------------------------------------------------ mailboxes */

static int s3box_mailbox_alloc_index(struct s3box_mailbox *mbox) {

  if (index_storage_mailbox_alloc_index(&mbox->box) < 0)
    return -1;

  mbox->hdr_ext_id = mail_index_ext_register(
      mbox->box.index, "s3box", sizeof(struct s3box_index_header),
      sizeof(struct s3box_index_record), sizeof(uint64_t));
  mbox->rec_ext_id = mbox->hdr_ext_id;
  return 0;
}

static int s3box_mailbox_open(struct mailbox *box) {

  struct s3box_mailbox *mbox = S3BOX_MAILBOX(box);
  s3boxDbMailbox_t row;
  s3boxDbError_t error;
  struct stat st;
  int ret;

  ret = s3boxDbMailboxByName(user_of(box), box->name, &row, &error);

  if (ret < 0) {
    s3box_set_db_error(box->storage, "looking up the mailbox", &error);
    return -1;
  }

  if (ret == 0) {
    mail_storage_set_error(box->storage, MAIL_ERROR_NOTFOUND,
                           T_MAIL_ERR_MAILBOX_NOT_FOUND(box->vname));
    return -1;
  }

  if (s3box_id_from_text(row.id, mbox->mailbox_id) < 0) {
    mailbox_set_critical(box, "s3box: the database gave id '%s'", row.id);
    return -1;
  }

  i_snprintf(mbox->id_text, sizeof mbox->id_text, "%s", row.id);

  /* in the database and not here yet: another host made it */
  if (stat(mailbox_get_path(box), &st) < 0) {
    if (errno != ENOENT) {
      mailbox_set_critical(box, "stat(%s) failed: %m", mailbox_get_path(box));
      return -1;
    }
    if (index_storage_mailbox_create(box, FALSE) < 0)
      return -1;
  }

  /* a host new to a big mailbox: start from what another host built */
  if (!s3box_save_only(box))
    s3box_snapshot_fetch(mbox);

  if (s3box_mailbox_alloc_index(mbox) < 0)
    return -1;

  if (index_storage_mailbox_open(box, FALSE) < 0)
    return -1;

  mail_index_modseq_enable(box->index);

  /* only to save into: a save goes to the database, never to the index, so
     the index need not be current - a delivery to a mailbox of half a
     million messages does not load them on a host that never had it */
  if (s3box_save_only(box))
    return 0;

  /* a fresh view of it: what other hosts did since this one last looked */
  if (s3box_sync(mbox, FALSE) < 0) {
    index_storage_mailbox_close(box);
    return -1;
  }

  return 0;
}

bool s3box_save_only(struct mailbox *box) {

  /* SAVEONLY: APPEND to a mailbox not selected, doveadm save. POST_SESSION:
     LMTP and LDA, which open it to deliver into. */
  return (box->flags & (MAILBOX_FLAG_SAVEONLY | MAILBOX_FLAG_POST_SESSION)) !=
         0;
}

/* what STATUS can be told from the mailbox's row and two counts. Not
   RECENT: \Recent is this host's, in its index (IMAP4rev2 dropped it) */
#define S3BOX_DB_STATUS_ITEMS                                                 \
  (STATUS_MESSAGES | STATUS_UNSEEN | STATUS_UIDNEXT | STATUS_UIDVALIDITY |   \
   STATUS_HIGHESTMODSEQ)

/**
 * STATUS of a mailbox not open here: from the database, one statement, no
 * index loaded - which on a host that never had the mailbox would mean all
 * of its messages. An open one answers from its index, which a sync has
 * just made current.
 */
static int s3box_mailbox_get_status(struct mailbox *box,
                                    enum mailbox_status_items items,
                                    struct mailbox_status *status_r) {

  s3boxDbMailbox_t row;
  s3boxDbError_t error;
  uint32_t messages, unseen;
  int ret;

  if (box->opened || items == 0 || (items & ~S3BOX_DB_STATUS_ITEMS) != 0)
    return index_storage_get_status(box, items, status_r);

  ret = s3boxDbStatus(user_of(box), box->name,
                      (items & (STATUS_MESSAGES | STATUS_UNSEEN)) != 0, &row,
                      &messages, &unseen, &error);

  if (ret < 0) {
    s3box_set_db_error(box->storage, "reading the mailbox status", &error);
    return -1;
  }

  /* not made yet, and Dovecot makes it when it is opened: INBOX, and the
     mailboxes with auto = create or subscribe. A client's first STATUS on
     a user's first login comes before anything opened them */
  if (ret == 0 && mailbox_is_autocreated(box))
    return index_storage_get_status(box, items, status_r);

  if (ret == 0) {
    mail_storage_set_error(box->storage, MAIL_ERROR_NOTFOUND,
                           T_MAIL_ERR_MAILBOX_NOT_FOUND(box->vname));
    return -1;
  }

  status_r->messages = messages;
  status_r->unseen = unseen;
  status_r->uidnext = row.nextUid;
  status_r->uidvalidity = row.uidValidity;
  status_r->highest_modseq = row.highestModseq;
  return 0;
}

/**
 * The mailbox list index keeps a STATUS of every mailbox, good while the
 * mailbox's index file has not changed. Here that says nothing: a save
 * without SELECT goes to the database only, and so does everything other
 * hosts do. Never good, then - STATUS comes from s3box_mailbox_get_status.
 */
static int s3box_list_index_has_changed(struct mailbox *box ATTR_UNUSED,
                                        struct mail_index_view *list_view
                                            ATTR_UNUSED,
                                        uint32_t seq ATTR_UNUSED,
                                        bool quick ATTR_UNUSED,
                                        const char **reason_r) {

  *reason_r = "s3box: the database has the mailbox, not this host";
  return 1;
}

static void s3box_mailbox_close(struct mailbox *box) {

  struct s3box_mailbox *mbox = S3BOX_MAILBOX(box);

  timeout_remove(&mbox->notify_to);
  index_storage_mailbox_close(box);
}

static uint32_t uid_validity_for(const struct mailbox_update *update) {

  /* 0: the database chooses one past the user's others */
  return update != NULL ? update->uid_validity : 0;
}

static int s3box_mailbox_update(struct mailbox *box,
                                const struct mailbox_update *update);

static int s3box_mailbox_create(struct mailbox *box,
                                const struct mailbox_update *update,
                                bool directory) {

  struct s3box_mailbox *mbox = S3BOX_MAILBOX(box);
  s3boxDbError_t error;
  guid_128_t id;
  char id_text[S3BOX_ID_TEXT];
  int ret;

  if (directory)
    return index_storage_mailbox_create(box, TRUE) < 0 ? -1 : 0;

  /* the row is there; this host makes its local copy (s3box_reconcile) */
  if (mbox->storage->adopting) {
    if (index_storage_mailbox_create(box, FALSE) < 0)
      return -1;
    return mailbox_open(box);
  }

  if (update != NULL && !guid_128_is_empty(update->mailbox_guid))
    memcpy(id, update->mailbox_guid, sizeof id);
  else
    s3box_guid_new(id);

  s3box_id_to_text(id, id_text);

  ret = s3boxDbMailboxCreate(user_of(box), box->name, id_text,
                             uid_validity_for(update), &error);

  if (ret < 0) {
    s3box_set_db_error(box->storage, "creating the mailbox", &error);
    return -1;
  }

  /* taken, by another host or another session; INBOX is anybody's to open */
  if (ret == 0 && !box->inbox_any) {
    mail_storage_set_error(box->storage, MAIL_ERROR_EXISTS,
                           "Mailbox already exists");
    return -1;
  }

  if (index_storage_mailbox_create(box, FALSE) < 0)
    return -1;

  if (mailbox_open(box) < 0)
    return -1;

  if (update != NULL && ret > 0)
    return s3box_mailbox_update(box, update);

  return 0;
}

static int s3box_mailbox_update(struct mailbox *box,
                                const struct mailbox_update *update) {

  struct s3box_mailbox *mbox = S3BOX_MAILBOX(box);
  s3boxDbError_t error;

  if (!box->opened && mailbox_open(box) < 0)
    return -1;

  if (update->uid_validity != 0 || update->min_next_uid != 0 ||
      update->min_highest_modseq != 0) {

    if (s3boxDbMailboxUpdate(mbox->id_text, update->uid_validity,
                             update->min_next_uid, update->min_highest_modseq,
                             &error) < 0) {
      s3box_set_db_error(box->storage, "updating the mailbox", &error);
      return -1;
    }

    if (s3box_sync(mbox, FALSE) < 0)
      return -1;
  }

  return index_storage_mailbox_update_common(box, update);
}

static int s3box_mailbox_delete(struct mailbox *box) {

  struct s3box_mailbox *mbox = S3BOX_MAILBOX(box);
  s3boxDbError_t error;
  char id_text[S3BOX_ID_TEXT] = "";
  PGresult *purged;

  /* the id before the mailbox closes; a \NoSelect directory has none */
  if (!box->opened && mailbox_open(box) == 0)
    i_snprintf(id_text, sizeof id_text, "%s", mbox->id_text);
  else if (box->opened)
    i_snprintf(id_text, sizeof id_text, "%s", mbox->id_text);

  /* expunges every message - through the sync, so the database learns it -
     and removes the local copy */
  if (index_storage_mailbox_delete(box) < 0)
    return -1;

  if (id_text[0] == '\0')
    return 0;

  purged = s3boxDbMailboxDelete(id_text, &error);

  if (purged == NULL) {
    s3box_set_db_error(box->storage, "deleting the mailbox", &error);
    return -1;
  }

  s3box_delete_blobs(mbox->storage, purged);
  return 0;
}

/**
 * Something here under a name the database has nothing at or below: the
 * cache of a mailbox that another host renamed or deleted, made when it was
 * opened to save into, which the list index never heard of. Gone, before a
 * rename to the name commits in the database and then fails here.
 */
static int drop_leftover(struct mailbox *dest) {

  const char *path, *why;
  struct stat st;
  s3boxDbError_t error;
  PGresult *rows;
  size_t len = strlen(dest->name);
  char sep = mailbox_list_get_hierarchy_sep(dest->list);
  bool used = FALSE;

  if (mailbox_get_path_to(dest, MAILBOX_LIST_PATH_TYPE_MAILBOX, &path) <= 0 ||
      lstat(path, &st) < 0)
    return 0;

  rows = s3boxDbMailboxes(user_of(dest), &error);

  if (rows == NULL) {
    s3box_set_db_error(dest->storage, "listing mailboxes", &error);
    return -1;
  }

  for (int row = 0; row < PQntuples(rows) && !used; ++row) {
    const char *name = PQgetvalue(rows, row, 1);
    used = strncmp(name, dest->name, len) == 0 &&
           (name[len] == '\0' || name[len] == sep);
  }
  PQclear(rows);

  if (used)
    return 0;

  if (unlink_directory(path, UNLINK_DIRECTORY_FLAG_RMDIR, &why) < 0 &&
      errno != ENOENT) {
    mailbox_set_critical(dest, "s3box: dropping the leftover %s: %s", path,
                         why);
    return -1;
  }

  mailbox_list_index_refresh_later(dest->list);
  return 0;
}

static int s3box_mailbox_rename(struct mailbox *src, struct mailbox *dest) {

  s3boxDbError_t error;
  int ret;

  if (drop_leftover(dest) < 0)
    return -1;

  ret = s3boxDbMailboxRename(user_of(src), src->name, dest->name,
                             mailbox_list_get_hierarchy_sep(src->list),
                             &error);

  if (ret < 0) {
    s3box_set_db_error(src->storage, "renaming the mailbox", &error);
    return -1;
  }

  if (ret == 0) {
    mail_storage_set_error(src->storage, MAIL_ERROR_EXISTS,
                           "Target mailbox already exists");
    return -1;
  }

  /* renamed: the database says so. The local copy is a cache - when it
     cannot follow, it is made again from the database */
  if (index_storage_mailbox_rename(src, dest) < 0) {
    e_warning(src->event, "s3box: renaming the local copy to %s: %s",
              dest->vname, mailbox_get_last_internal_error(src, NULL));
    (void)s3box_reconcile_list(dest->list, FALSE);
  }

  return 0;
}

static int s3box_mailbox_exists(struct mailbox *box, bool auto_boxes,
                                enum mailbox_existence *existence_r) {

  s3boxDbMailbox_t row;
  s3boxDbError_t error;
  int ret;

  ret = s3boxDbMailboxByName(user_of(box), box->name, &row, &error);

  if (ret < 0) {
    s3box_set_db_error(box->storage, "looking up the mailbox", &error);
    return -1;
  }

  if (ret > 0) {
    *existence_r = MAILBOX_EXISTENCE_SELECT;
    return 0;
  }

  /* not a mailbox; it may still be a directory with mailboxes below it */
  if (index_storage_mailbox_exists(box, auto_boxes, existence_r) < 0)
    return -1;

  if (*existence_r == MAILBOX_EXISTENCE_SELECT)
    *existence_r = MAILBOX_EXISTENCE_NONE;

  return 0;
}

static int s3box_mailbox_get_metadata(struct mailbox *box,
                                      enum mailbox_metadata_items items,
                                      struct mailbox_metadata *metadata_r) {

  struct s3box_mailbox *mbox = S3BOX_MAILBOX(box);

  if (index_mailbox_get_metadata(box, items, metadata_r) < 0)
    return -1;

  if ((items & MAILBOX_METADATA_GUID) != 0) {
    if (!box->opened && mailbox_open(box) < 0)
      return -1;
    memcpy(metadata_r->guid, mbox->mailbox_id, sizeof(metadata_r->guid));
  }

  return 0;
}

struct mail_storage s3box_storage = {
    .name = S3BOX_STORAGE_NAME,
    .class_flags = MAIL_STORAGE_CLASS_FLAG_FILE_PER_MSG |
                   MAIL_STORAGE_CLASS_FLAG_HAVE_MAIL_GUIDS |
                   MAIL_STORAGE_CLASS_FLAG_BINARY_DATA,
    .event_category = &event_category_s3box,

    .v =
        {
            s3box_storage_alloc,
            s3box_storage_create,
            s3box_storage_destroy,
            NULL,
            NULL,
            s3box_mailbox_alloc,
            NULL,
            mail_storage_list_index_rebuild,
        },
};

struct mailbox s3box_mailbox = {
    .v = {
        index_storage_is_readonly,
        index_storage_mailbox_enable,
        s3box_mailbox_exists,
        s3box_mailbox_open,
        s3box_mailbox_close,
        index_storage_mailbox_free,
        s3box_mailbox_create,
        s3box_mailbox_update,
        s3box_mailbox_delete,
        s3box_mailbox_rename,
        s3box_mailbox_get_status,
        s3box_mailbox_get_metadata,
        index_storage_set_subscribed,
        index_storage_attribute_set,
        index_storage_attribute_get,
        index_storage_attribute_iter_init,
        index_storage_attribute_iter_next,
        index_storage_attribute_iter_deinit,
        s3box_list_index_has_changed,
        index_storage_list_index_update_sync,
        s3box_storage_sync_init,
        index_mailbox_sync_next,
        index_mailbox_sync_deinit,
        NULL,
        s3box_notify_changes,
        index_transaction_begin,
        index_transaction_commit,
        index_transaction_rollback,
        NULL,
        s3box_mail_alloc,
        index_storage_search_init,
        index_storage_search_deinit,
        index_storage_search_next_nonblock,
        index_storage_search_next_update_seq,
        index_storage_search_next_match_mail,
        s3box_save_alloc,
        s3box_save_begin,
        s3box_save_continue,
        s3box_save_finish,
        s3box_save_cancel,
        s3box_copy,
        s3box_transaction_save_commit_pre,
        s3box_transaction_save_commit_post,
        s3box_transaction_save_rollback,
        index_storage_is_inconsistent,
    }};
