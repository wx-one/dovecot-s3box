#ifndef S3BOX_STORAGE_H
#define S3BOX_STORAGE_H

/**
 * s3box: a Dovecot mail storage whose state is in CockroachDB and whose
 * messages are objects, behind lib-fs.
 *
 * The local index is a cache. What a host changes goes to the database when
 * the mailbox syncs, and what other hosts changed comes back the same way, so
 * any number of hosts can serve one mailbox at a time, and an index lost is
 * pulled again whole. A message is an object `m/<guid>` that never changes;
 * the database says which mailbox it is in, under which uid, with which
 * flags.
 */

#include "index-storage.h"
#include "fs-api.h"

#include "s3box-db.h"

#define S3BOX_STORAGE_NAME "s3box"

/** How often a mailbox with someone waiting on it (IDLE) asks for changes. */
#define S3BOX_NOTIFY_MSECS 5000
/* the same with s3box-notify there, in case it is not running */
#define S3BOX_NOTIFY_BACKUP_MSECS 60000
/* in s3box_notify_dir: where s3box-notify takes word of changes */
#define S3BOX_NOTIFY_SOCKET ".socket"

/** The index header's own part: which database row this index caches. */
struct s3box_index_header {
  guid_128_t mailbox_id;
  /* every change up to this modseq is in the index */
  uint64_t last_modseq;
};

/** Per message: the object, and what is known of it without fetching it. */
struct s3box_index_record {
  guid_128_t guid;
  uint64_t size;
  uint32_t received_date;
  uint32_t save_date;
};

struct s3box_storage {
  struct mail_storage storage;
  struct fs *blob_fs;
  /* s3box_notify_dir, NULL when it is not set */
  char *notify_dir;
  /* s3box_index_snapshot: from how many messages an index goes to S3 */
  unsigned int snapshot_min;

  /* making the local copy of a mailbox that is in the database already */
  bool adopting;
};

struct s3box_mailbox {
  struct mailbox box;
  struct s3box_storage *storage;

  uint32_t hdr_ext_id;
  uint32_t rec_ext_id;

  /* the database row; empty until the mailbox is open */
  guid_128_t mailbox_id;
  char id_text[S3BOX_ID_TEXT];

  struct timeout *notify_to;
  uint64_t notify_seen;

  /* the index came from a snapshot; rows pulled on top of it since */
  bool from_snapshot;
  /* the index was rebuilt or came from a snapshot: its own modseq count
     may be past the database's, which the next sync looks at once */
  bool lift_pending;
  unsigned int pulled;
  /* messages in the last rebuild, 0 when the last sync was none */
  unsigned int rebuilt;
};

#define S3BOX_STORAGE(s) container_of(s, struct s3box_storage, storage)
#define S3BOX_MAILBOX(s) container_of(s, struct s3box_mailbox, box)

extern struct mail_storage s3box_storage;
extern struct mail_vfuncs s3box_mail_vfuncs;

/* the uuid text of a guid, and back */
void s3box_id_to_text(const guid_128_t id, char text[S3BOX_ID_TEXT]);
int s3box_id_from_text(const char *text, guid_128_t id);

/** The object of a message: m/<32 hex digits>. */
const char *s3box_blob_path(const guid_128_t guid);

/** A guid unique across every host: all 128 bits random. Dovecot's own is
    time, pid and a hash of the hostname - two containers with one hostname
    and pids of their own made the same one, one message overwrote another. */
void s3box_guid_new(guid_128_t guid);

/** Whose mail a namespace holds: its owner, also when someone else looks. */
const char *s3box_owner(struct mail_namespace *ns);

/** Objects nothing points at any more, deleted; a failure only logged. */
void s3box_delete_blobs(struct s3box_storage *storage, PGresult *purged);

void s3box_set_db_error(struct mail_storage *storage, const char *what,
                        const s3boxDbError_t *error);

/** Push what this host changed, pull what the others did. */
int s3box_sync(struct s3box_mailbox *mbox, bool full);
struct mailbox_sync_context *
s3box_storage_sync_init(struct mailbox *box, enum mailbox_sync_flags flags);

/* tell the local s3box-notify of every change (s3box_notify_dir) */
void s3box_notify_init(const char *dir);
void s3box_notify_deinit(void);

/* s3box-snapshot.c: the index of a big mailbox in S3 */
void s3box_snapshot_fetch(struct s3box_mailbox *mbox);
void s3box_snapshot_store(struct s3box_mailbox *mbox);
/* from this many messages a rebuilt index is written out whole */
#define S3BOX_INDEX_WRITE_MIN 1000
bool s3box_index_write(struct s3box_mailbox *mbox);
void s3box_snapshot_consider(struct s3box_mailbox *mbox, bool rebuilt,
                             unsigned int messages);

/** Opened to save into and nothing else: no sync, the index may be stale. */
bool s3box_save_only(struct mailbox *box);
void s3box_notify_changes(struct mailbox *box);

struct mail *s3box_mail_alloc(struct mailbox_transaction_context *t,
                              enum mail_fetch_field wanted_fields,
                              struct mailbox_header_lookup_ctx *wanted_headers);

struct mail_save_context *
s3box_save_alloc(struct mailbox_transaction_context *t);
/** The record the message a transaction saved last will have, if any. */
bool s3box_save_record(struct mailbox_transaction_context *t,
                       struct s3box_index_record *rec);
int s3box_save_begin(struct mail_save_context *ctx, struct istream *input);
int s3box_save_continue(struct mail_save_context *ctx);
int s3box_save_finish(struct mail_save_context *ctx);
void s3box_save_cancel(struct mail_save_context *ctx);
int s3box_copy(struct mail_save_context *ctx, struct mail *mail);
int s3box_transaction_save_commit_pre(struct mail_save_context *ctx);
void s3box_transaction_save_commit_post(
    struct mail_save_context *ctx,
    struct mail_index_transaction_commit_result *result);
void s3box_transaction_save_rollback(struct mail_save_context *ctx);

/** Local mailboxes made and dropped to match the database. */
int s3box_reconcile(struct mail_namespace *ns);
int s3box_reconcile_list(struct mailbox_list *list, bool subscriptions);

/* acl_driver = s3box, registered when the ACL plugin is loaded */
void s3box_acl_register(void);
void s3box_acl_unregister(void);

#endif
