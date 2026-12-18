#ifndef S3BOX_DB_H
#define S3BOX_DB_H

/**
 * The mail state in CockroachDB: what s3box asks of it, one call per thing
 * the storage needs, each a transaction of its own.
 *
 * Every call runs on a meta task (host.h) and returns when it is over. A
 * transaction CockroachDB aborts to keep it serializable (40001) is run again
 * from the start, so a caller sees either the whole of it or an error.
 *
 * Guids go in and out as 32 hex digits and mailbox ids as uuid text: the
 * columns are BYTES and UUID, the conversions are in the SQL.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <libpq-fe.h>

#define S3BOX_ID_TEXT 37    /* 36 characters of a uuid and the terminator */
#define S3BOX_GUID_TEXT 33  /* 32 hex digits and the terminator */

/**
 * How far a mailbox's highest_modseq moves with every change.
 *
 * Each host's index counts modseqs of its own as well: a client's STORE
 * counts one before the sync takes it to the database, and the sync's own
 * index transaction counts a few more. Those counts only ever add up to a
 * handful between two syncs. With the database a whole step ahead of
 * anything a host has seen, the database's value is always the larger one,
 * and lifting the index's modseqs to it (they only ever go up) leaves every
 * host with exactly the database's modseqs. 2^16 a change leaves 2^47
 * changes to a mailbox.
 */
#define S3BOX_MODSEQ_STEP 65536

/* the last uid IMAP has */
#define S3BOX_UID_MAX 4294967295UL
/* from here the janitor gives a mailbox a new uid_validity and uids from 1:
   half the uids are left, years of headroom for its next run */
#define S3BOX_RENUMBER_AT 2147483648UL

typedef struct {
  char id[S3BOX_ID_TEXT];
  uint32_t uidValidity;
  uint32_t nextUid;
  uint64_t highestModseq;
  /* the newest tombstone the janitor removed: an index that pulled last
     before it compares itself whole */
  uint64_t purgedModseq;
} s3boxDbMailbox_t;

/** One message for appendMessages: a new blob, or a copy of one. */
typedef struct {
  char guid[S3BOX_GUID_TEXT];
  uint32_t flags;
  const char *keywords; /* space separated, "" for none */
  int64_t receivedAt;
  int64_t savedAt;
  int64_t size;
  bool copy; /* the blob must already be there */
  /* the uid asked for (dsync keeps a mailbox's uids), 0 for the next */
  uint32_t uid;
} s3boxDbNew_t;

typedef enum {
  S3BOX_CHANGE_FLAGS,
  S3BOX_CHANGE_KEYWORD_ADD,
  S3BOX_CHANGE_KEYWORD_REMOVE,
  S3BOX_CHANGE_EXPUNGE,
} s3boxDbChangeKind_t;

/** A change a host made in its index, to be made where it counts: uid1 to
 * uid2 are messages the index has (the sync gives one change per message). */
typedef struct {
  s3boxDbChangeKind_t kind;
  uint32_t uid1, uid2;
  uint8_t addFlags, removeFlags;
  const char *keyword;
} s3boxDbChange_t;

/** What went wrong, for the storage's error. */
typedef struct {
  char why[256];
  char state[6]; /* SQLSTATE, "" when it was not the database answering */
} s3boxDbError_t;

/** The connection string, libpq's: `host=... dbname=...` or a URL. */
void s3boxDbConfigure(const char *conninfo);
void s3boxDbClose(void);

/** 1 and the row, 0 when there is no such mailbox, -1 on error. */
int s3boxDbMailboxByName(const char *user, const char *name,
                         s3boxDbMailbox_t *mailbox, s3boxDbError_t *error);
int s3boxDbMailboxById(const char *id, s3boxDbMailbox_t *mailbox,
                       s3boxDbError_t *error);

/**
 * The mailbox's row and, when counts is set, how many messages it has and
 * how many of them are not \Seen: STATUS without an index. 1, 0 when there
 * is no such mailbox, -1 on error.
 */
int s3boxDbStatus(const char *user, const char *name, bool counts,
                  s3boxDbMailbox_t *mailbox, uint32_t *messages,
                  uint32_t *unseen, s3boxDbError_t *error);

/**
 * Every mailbox of a user: a result with id, name and uid_validity, which the
 * caller clears. NULL on error.
 */
PGresult *s3boxDbMailboxes(const char *user, s3boxDbError_t *error);

/** A user's subscriptions: a result with name, which the caller clears. */
PGresult *s3boxDbSubscriptions(const char *user, s3boxDbError_t *error);

/** Subscribed or not any more; either twice is no error. */
int s3boxDbSubscribe(const char *user, const char *name, bool set,
                     s3boxDbError_t *error);

/** 1 made, 0 when the name is taken, -1 on error. */
int s3boxDbMailboxCreate(const char *user, const char *name, const char *id,
                         uint32_t uidValidity, s3boxDbError_t *error);

/**
 * The mailbox and everything below it renamed: `from` and every name that
 * starts with `from` and the separator. 1 done, 0 when a new name is taken,
 * -1 on error.
 */
int s3boxDbMailboxRename(const char *user, const char *from, const char *to,
                         char separator, s3boxDbError_t *error);

/**
 * The mailbox row gone, and with it its messages. Blobs that nothing else
 * points at are deleted with it: their guids come back in a result the
 * caller clears and deletes from the object store, or NULL on error.
 */
PGresult *s3boxDbMailboxDelete(const char *id, s3boxDbError_t *error);

/**
 * What dsync and doveadm mailbox update ask for: a uid_validity, and floors
 * for next_uid and highest_modseq. 0 leaves a value as it is.
 */
int s3boxDbMailboxUpdate(const char *id, uint32_t uidValidity,
                         uint32_t minNextUid, uint64_t minHighestModseq,
                         s3boxDbError_t *error);

/**
 * The mailbox's modseqs moved past `floor`: highest_modseq to a step above
 * it, and every live message to that. For an index whose own count ran
 * ahead of the database (a rebuilt one: a reset does not take the count
 * back); every host pulls the messages again and lands on the new value.
 */
int s3boxDbLift(const char *id, uint64_t floor, s3boxDbError_t *error);

/**
 * Messages into a mailbox, in one transaction: their uids, consecutive from
 * *firstUid, and the mailbox's uid_validity. A copy fails the whole of it
 * when its blob is gone (ENOENT in the error's why).
 *
 * When every message asks for a uid, ascending and none below the
 * mailbox's next_uid, they get those: *firstUid is 0 then, and the uids are
 * the messages' own. Otherwise what they asked for is not to be had - those
 * uids may have been given out - and they get the next ones, as Dovecot's
 * own storages do (dsync sees and mends it).
 */
int s3boxDbAppend(const char *id, const s3boxDbNew_t *messages, size_t count,
                  uint32_t *firstUid, uint32_t *uidValidity,
                  s3boxDbError_t *error);

/**
 * Changes a host made, in transactions of at most a thousand messages, each
 * under a new modseq. The blobs
 * its expunges left with nothing pointing at them are deleted: their guids
 * come back in *purged, a result the caller clears, or NULL when there are
 * none.
 */
int s3boxDbPush(const char *id, const s3boxDbChange_t *changes, size_t count,
                PGresult **purged, s3boxDbError_t *error);

/**
 * Everything that changed in a mailbox after `since`, and where the mailbox
 * stands, read in one transaction: rows of uid, guid, flags, keywords,
 * modseq, expunged, received_at, saved_at, size, by uid. With since 0 the
 * expunged are left out. The caller clears the result. 1 done, 0 when the
 * mailbox is gone, -1 on error.
 */
int s3boxDbPull(const char *id, uint64_t since, s3boxDbMailbox_t *mailbox,
                PGresult **rows, s3boxDbError_t *error);

/** Column numbers of a pulled row. */
enum {
  S3BOX_ROW_UID,
  S3BOX_ROW_GUID,
  S3BOX_ROW_FLAGS,
  S3BOX_ROW_KEYWORDS,
  S3BOX_ROW_MODSEQ,
  S3BOX_ROW_EXPUNGED,
  S3BOX_ROW_RECEIVED,
  S3BOX_ROW_SAVED,
  S3BOX_ROW_SIZE,
};

/**
 * Told of every database transaction, for metrics: begin before it with
 * what it is ("db push", "db append", ...), end after it with the token
 * begin gave, how many attempts it took (more than one: conflicts retried),
 * whether it worked, and the SQLSTATE if there was one.
 */
typedef void *s3boxDbBegin_t(const char *what);
typedef void s3boxDbEnd_t(void *token, int attempts, int ok,
                          const char *state);
void s3boxDbObserve(s3boxDbBegin_t *begin, s3boxDbEnd_t *end);

/**
 * Told after a mailbox changed in the database - a save, a push of flags or
 * expunges, a delete, an update - with its id: for s3box-notify, so that
 * other hosts' IDLE hears of it. Called after the commit, also when only
 * part of a push went through.
 */
typedef void s3boxDbChanged_t(const char *id);
void s3boxDbOnChange(s3boxDbChanged_t *changed);

/* ----------------------------------------------------------------- dict */

typedef enum {
  S3BOX_DICT_SET,
  S3BOX_DICT_UNSET,
  S3BOX_DICT_INC,
} s3boxDbDictKind_t;

typedef struct {
  s3boxDbDictKind_t kind;
  const char *owner; /* the user for priv/ keys, "" for shared/ ones */
  const char *key;
  const char *value; /* SET */
  long long diff;    /* INC */
} s3boxDbDictChange_t;

/** The value of a key: a result with value (no row: none). NULL on error. */
PGresult *s3boxDbDictGet(const char *owner, const char *key,
                         s3boxDbError_t *error);

/** Every key starting with `prefix`: key, value, in key order. */
PGresult *s3boxDbDictIter(const char *owner, const char *prefix,
                          s3boxDbError_t *error);

/**
 * Changes in one transaction. 1 applied, 0 applied but an increment found
 * no key, -1 on error.
 */
int s3boxDbDictApply(const s3boxDbDictChange_t *changes, size_t count,
                     s3boxDbError_t *error);

/* ------------------------------------------------------------------ acls */

/**
 * ACLs of a user's mailboxes: name, content, version. One mailbox when name
 * is not NULL, every one that has an ACL otherwise. NULL on error.
 */
PGresult *s3boxDbAcls(const char *user, const char *name,
                      s3boxDbError_t *error);

/**
 * A mailbox's ACL written, if it is still at `version` (0: it has none yet).
 * 1 written, 0 when another write came first - read and do it again.
 */
int s3boxDbAclPut(const char *user, const char *name, const char *content,
                  uint64_t version, s3boxDbError_t *error);

#endif
