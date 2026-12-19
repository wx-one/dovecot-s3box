/**
 * The mail state in CockroachDB. See s3box-db.h.
 *
 * One connection per process, opened on first use and opened again when it
 * breaks. Dovecot's mail processes serve one user at a time and one command
 * at a time, so there is never a second statement waiting for it.
 *
 * Each call is a function of the shape `body(tx, db, context)` run inside
 * `transact`: BEGIN, the body, COMMIT, and the whole of it again when
 * CockroachDB answers 40001 - the transaction lost a conflict to another one
 * and must be retried by its client, which this is.
 */
#include <meta_pg.h>
#include <meta_tasks.h>
#include <meta_text.h>

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "host.h"
#include "s3box-db.h"

/* attempts at one transaction. Conflicts on a busy mailbox come in waves:
   the pauses grow to a second and are spread at random, so those who lost
   do not meet again at the same moment - some 15 s in all */
#define RETRIES 25
#define PAUSE_MAX_MS 1000L

/** The pause before attempt `attempt` + 1: up to 5 ms << attempt, 1 s at
    most, somewhere between half and all of it. */
static long pauseMs(int attempt) {

  long full = attempt < 8 ? 5L << attempt : PAUSE_MAX_MS;

  if (full > PAUSE_MAX_MS)
    full = PAUSE_MAX_MS;
  return full / 2 + (long)(random() % (full / 2 + 1));
}

/* the longest a statement may take: the biggest is a thousand rows */
#define S3BOX_STATEMENT_TIMEOUT "60s"

/* s3box_db as it was given, and as it is used */
static char *given;
static char *conninfo;
static PGconn *connection;

void s3boxDbConfigure(const char *text) {

  /* every login asks: the same answer keeps the connection */
  if (given != NULL && strcmp(given, text) == 0)
    return;

  free(given);
  free(conninfo);
  given = strdup(text);

  /* a host that does not answer fails the login, not hangs it */
  text_t full = strstr(text, "connect_timeout") == NULL
                    ? TEXT`${text} connect_timeout=10`
                    : TEXT`${text}`;
  conninfo = full.owned();

  s3boxDbClose();
}

typedef struct {
  s3boxDbError_t *error;
  bool retry;
  /* the connection broke under a statement */
  bool lost;
  /* an earlier attempt's COMMIT may have gone through: the node died
     under it, or CockroachDB said so (40003). A body that would do its
     work twice if it did checks first. */
  bool unsure;
} tx_t;

typedef int (*body_t)(tx_t *tx, PGconn *db, void *context);

/** `text` into `into`, cut to fit. */
static void copy(char *into, size_t room, const char *text) {
  text_t all = TEXT`${text}`;
  all.into(into, room);
}

static void failWith(s3boxDbError_t *error, const char *state,
                     const char *why) {

  size_t length;

  copy(error->state, sizeof error->state, state);
  copy(error->why, sizeof error->why, why);

  /* libpq ends its messages with a newline, which an error line should not */
  length = strlen(error->why);
  while (length > 0 && error->why[length - 1] in {'\n', ' '})
    error->why[--length] = '\0';
}

static void *closeTask(void *unused) {

  (void)unused;

  if (connection != NULL) {
    PGconn *held = connection;
    connection = NULL;
    held.close();
  }

  return NULL;
}

void s3boxDbClose(void) {

  if (connection != NULL)
    dms3Run(closeTask, NULL, "db close");
}

/** The connection, opened if there is none or it broke: 0, or -1. */
static int db(s3boxDbError_t *error) {

  if (connection != NULL && PQstatus(connection) == CONNECTION_OK)
    return 0;

  closeTask(NULL);

  if (conninfo == NULL) {
    failWith(error, "", "s3box_db is not set");
    return -1;
  }

  connection = meta_pgOpen(conninfo);

  if (connection == NULL || PQstatus(connection) != CONNECTION_OK) {
    failWith(error, "",
             connection != NULL ? PQerrorMessage(connection)
                                : "out of memory connecting");
    closeTask(NULL);
    return -1;
  }

  /* no statement waits for ever: the process waiting on it cannot be
     stopped meanwhile (SIGTERM ends Dovecot's loop, not this one). A
     statement_timeout in s3box_db (options='-c statement_timeout=...') is
     the one that counts. */
  if (strstr(conninfo, "statement_timeout") == NULL) {

    PGresult *result = connection.query(
        "SET statement_timeout = '" S3BOX_STATEMENT_TIMEOUT "'");

    if (result == NULL || meta_pgFailed(result)) {
      failWith(error, "",
               result != NULL ? PQresultErrorMessage(result)
                              : PQerrorMessage(connection));
      closeTask(NULL);
      return -1;
    }
  }

  return 0;
}

/** One statement. NULL, and the reason in tx, when it failed. */
static PGresult *ask(tx_t *tx, PGconn *conn, const sql_t *query) {

  PGresult *result = conn.ask(query);

  if (result == NULL) {
    failWith(tx->error, "", PQerrorMessage(conn));
    /* the connection is gone: the next transaction opens another */
    closeTask(NULL);
    tx->retry = true;
    tx->lost = true;
    return NULL;
  }

  if (meta_pgFailed(result)) {

    const char *state = PQresultErrorField(result, PG_DIAG_SQLSTATE);

    failWith(tx->error, state ?: "", PQresultErrorMessage(result));
    tx->retry = state != NULL && strcmp(state, "40001") == 0;
    PQclear(result);
    return NULL;
  }

  return result;
}

/** A statement whose rows nobody wants. */
static int run(tx_t *tx, PGconn *conn, const sql_t *query) {

  PGresult *result = ask(tx, conn, query);

  return result != NULL ? 0 : -1;
}

/** A result kept for the caller, let go before an attempt fills it again. */
static void drop(PGresult **rows) {

  if (*rows != NULL) {
    PQclear(*rows);
    *rows = NULL;
  }
}

/** BEGIN, the body, COMMIT; again from the start when that is the answer. */
static int transact(body_t body, void *context, s3boxDbError_t *error,
                    int *attempts) {

  sql_t begin = SQL`BEGIN ISOLATION LEVEL SERIALIZABLE`;
  sql_t commit = SQL`COMMIT`;
  sql_t rollback = SQL`ROLLBACK`;
  bool unsure = false;

  defer begin.release();
  defer commit.release();
  defer rollback.release();

  for (int attempt = 0; attempt < RETRIES; ++attempt) {

    tx_t tx = {.error = error, .retry = false, .unsure = unsure};
    PGconn *conn;
    int answer;

    *attempts = attempt + 1;

    if (db(error) < 0) {
      if (attempt + 1 < RETRIES) {
        meta_sleepMs(pauseMs(attempt + 3));
        continue;
      }
      return -1;
    }

    conn = connection;

    if (run(&tx, conn, &begin) < 0) {
      if (tx.retry)
        continue;
      return -1;
    }

    answer = body(&tx, conn, context);

    if (answer >= 0) {

      if (run(&tx, conn, &commit) == 0)
        return answer;

      /* whether it committed nobody knows: the next attempt has to ask */
      if (tx.lost || strcmp(error->state, "40003") == 0) {
        unsure = true;
        tx.retry = true;
      }
    }

    if (connection != NULL) {
      s3boxDbError_t ignored = {{0}, {0}};
      tx_t quiet = {.error = &ignored, .retry = false};
      run(&quiet, connection, &rollback);
    }

    if (!tx.retry)
      return -1;

    /* a conflict: the other transaction is done in a moment */
    meta_sleepMs(pauseMs(attempt));
  }

  return -1;
}

/* ------------------------------------------------ calls, run as tasks */

typedef struct {
  body_t body;
  void *context;
  s3boxDbError_t *error;
  int answer;
  int attempts;
} call_t;

static s3boxDbBegin_t *observeBegin;
static s3boxDbEnd_t *observeEnd;

void s3boxDbObserve(s3boxDbBegin_t *begin, s3boxDbEnd_t *end) {
  observeBegin = begin;
  observeEnd = end;
}

static s3boxDbChanged_t *onChanged;

void s3boxDbOnChange(s3boxDbChanged_t *changed) { onChanged = changed; }

static void changed(const char *id) {
  if (onChanged != NULL)
    onChanged(id);
}

static void *callTask(void *raw) {

  call_t *call = raw;

  call->answer =
      transact(call->body, call->context, call->error, &call->attempts);
  return NULL;
}

static int inTask(body_t body, void *context, s3boxDbError_t *error,
                  const char *what) {

  call_t call = {.body = body, .context = context, .error = error};
  void *token = observeBegin != NULL ? observeBegin(what) : NULL;

  error->why[0] = '\0';
  error->state[0] = '\0';

  dms3Run(callTask, &call, what);

  if (observeEnd != NULL)
    observeEnd(token, call.attempts, call.answer >= 0, error->state);

  return call.answer;
}

static uint64_t number(const PGresult *result, int row, int column) {
  return strtoull(PQgetvalue(result, row, column), NULL, 10);
}

static void readMailbox(const PGresult *result, int row,
                        s3boxDbMailbox_t *mailbox) {

  copy(mailbox->id, sizeof mailbox->id, PQgetvalue(result, row, 0));
  mailbox->uidValidity = (uint32_t)number(result, row, 1);
  mailbox->nextUid = (uint32_t)number(result, row, 2);
  mailbox->highestModseq = number(result, row, 3);
  mailbox->purgedModseq = number(result, row, 4);
}

/* ----------------------------------------------------------- mailboxes */


typedef struct {
  const char *user, *name, *id;
  s3boxDbMailbox_t *mailbox;
} lookup_t;

static int lookupBody(tx_t *tx, PGconn *conn, void *raw) {

  lookup_t *at = raw;
  sql_t query = at->id != NULL
                    ? SQL`select id::text, uid_validity, next_uid,
                                 highest_modseq, purged_modseq
                          from mailboxes where id = ${at->id}::uuid`
                    : SQL`select id::text, uid_validity, next_uid,
                                 highest_modseq, purged_modseq
                          from mailboxes
                          where user_name = ${at->user}
                            and name = ${at->name}`;

  defer query.release();

  PGresult *result = ask(tx, conn, &query);

  if (result == NULL)
    return -1;

  if (PQntuples(result) == 0)
    return 0;

  readMailbox(result, 0, at->mailbox);
  return 1;
}

int s3boxDbMailboxByName(const char *user, const char *name,
                         s3boxDbMailbox_t *mailbox, s3boxDbError_t *error) {

  lookup_t at = {.user = user, .name = name, .mailbox = mailbox};
  return inTask(lookupBody, &at, error, "db mailbox");
}

int s3boxDbMailboxById(const char *id, s3boxDbMailbox_t *mailbox,
                       s3boxDbError_t *error) {

  lookup_t at = {.id = id, .mailbox = mailbox};
  return inTask(lookupBody, &at, error, "db mailbox");
}

typedef struct {
  const char *user, *name;
  bool counts;
  s3boxDbMailbox_t *mailbox;
  uint32_t messages, unseen;
} status_t;

static int statusBody(tx_t *tx, PGconn *conn, void *raw) {

  status_t *at = raw;
  /* 8: MAIL_SEEN. The rows of one mailbox are next to each other in the
     primary key: one range scanned, nothing sent but two numbers. */
  sql_t query = at->counts
                    ? SQL`select m.id::text, m.uid_validity, m.next_uid,
                                 m.highest_modseq, m.purged_modseq,
                                 c.messages, c.unseen
                          from mailboxes m,
                               lateral (select count(*) as messages,
                                               count(*) filter (
                                                 where flags & 8 = 0)
                                                 as unseen
                                        from messages
                                        where mailbox_id = m.id
                                          and not expunged) c
                          where m.user_name = ${at->user}
                            and m.name = ${at->name}`
                    : SQL`select id::text, uid_validity, next_uid,
                                 highest_modseq, purged_modseq, 0, 0
                          from mailboxes
                          where user_name = ${at->user}
                            and name = ${at->name}`;

  defer query.release();

  PGresult *result = ask(tx, conn, &query);

  if (result == NULL)
    return -1;

  if (PQntuples(result) == 0)
    return 0;

  readMailbox(result, 0, at->mailbox);
  at->messages = (uint32_t)number(result, 0, 5);
  at->unseen = (uint32_t)number(result, 0, 6);
  return 1;
}

int s3boxDbStatus(const char *user, const char *name, bool counts,
                  s3boxDbMailbox_t *mailbox, uint32_t *messages,
                  uint32_t *unseen, s3boxDbError_t *error) {

  status_t at = {.user = user, .name = name, .counts = counts,
                 .mailbox = mailbox};
  int ret = inTask(statusBody, &at, error, "db status");

  *messages = at.messages;
  *unseen = at.unseen;
  return ret;
}

typedef struct {
  const char *user;
  PGresult *rows;
} list_t;

static int listBody(tx_t *tx, PGconn *conn, void *raw) {

  list_t *at = raw;
  /* \x01 in a name: a mailbox on its way out, renumbered by the janitor */
  sql_t query = SQL`select id::text, name, uid_validity from mailboxes
                    where user_name = ${at->user}
                      and strpos(name, e'\x01') = 0
                    order by name`;

  defer query.release();

  drop(&at->rows);
  at->rows = ask(tx, conn, &query);
  return at->rows != NULL ? 0 : -1;
}

PGresult *s3boxDbMailboxes(const char *user, s3boxDbError_t *error) {

  list_t at = {.user = user};

  if (inTask(listBody, &at, error, "db mailboxes") < 0) {
    drop(&at.rows);
    return NULL;
  }

  return at.rows;
}

/* -------------------------------------------------------- subscriptions */

static int subscriptionsBody(tx_t *tx, PGconn *conn, void *raw) {

  list_t *at = raw;
  sql_t query = SQL`select name from subscriptions
                    where user_name = ${at->user} order by name`;

  defer query.release();

  drop(&at->rows);
  at->rows = ask(tx, conn, &query);
  return at->rows != NULL ? 0 : -1;
}

PGresult *s3boxDbSubscriptions(const char *user, s3boxDbError_t *error) {

  list_t at = {.user = user};

  if (inTask(subscriptionsBody, &at, error, "db subscriptions") < 0) {
    drop(&at.rows);
    return NULL;
  }

  return at.rows;
}

typedef struct {
  const char *user, *name;
  bool set;
} subscribe_t;

static int subscribeBody(tx_t *tx, PGconn *conn, void *raw) {

  subscribe_t *at = raw;
  sql_t query = at->set
                    ? SQL`insert into subscriptions (user_name, name)
                          values (${at->user}, ${at->name})
                          on conflict do nothing`
                    : SQL`delete from subscriptions
                          where user_name = ${at->user}
                            and name = ${at->name}`;

  defer query.release();

  return run(tx, conn, &query);
}

int s3boxDbSubscribe(const char *user, const char *name, bool set,
                     s3boxDbError_t *error) {

  subscribe_t at = {.user = user, .name = name, .set = set};
  return inTask(subscribeBody, &at, error, "db subscribe");
}

typedef struct {
  const char *user, *name, *id;
  uint32_t uidValidity;
} create_t;

static int createBody(tx_t *tx, PGconn *conn, void *raw) {

  create_t *at = raw;
  long now = (long)time(NULL);
  long asked = (long)at->uidValidity;
  /* the user's count moves on: to the one asked for (dsync keeps a
     mailbox's), or else past the last one given, and never below now - so
     a mailbox deleted and made again in the same second gets a new one */
  sql_t count = SQL`insert into uid_validities (user_name, last)
                    values (${at->user},
                            case when ${asked}::int8 > 0 then ${asked}::int8
                                 else ${now}::int8 end)
                    on conflict (user_name) do update
                    set last = case when ${asked}::int8 > 0
                                    then greatest(uid_validities.last,
                                                  ${asked}::int8)
                                    else greatest(uid_validities.last + 1,
                                                  ${now}::int8) end
                    returning last`;

  defer count.release();

  PGresult *counted = ask(tx, conn, &count);

  if (counted == NULL)
    return -1;

  long validity = asked > 0 ? asked : (long)number(counted, 0, 0);
  sql_t query = SQL`insert into mailboxes
                      (id, user_name, name, uid_validity, next_uid,
                       highest_modseq, created_at)
                    values (${at->id}::uuid, ${at->user}, ${at->name},
                            ${validity}, 1, 1, ${now})
                    on conflict (user_name, name) do nothing
                    returning id`;

  defer query.release();

  PGresult *made = ask(tx, conn, &query);

  if (made == NULL)
    return -1;

  return PQntuples(made) > 0;
}

int s3boxDbMailboxCreate(const char *user, const char *name, const char *id,
                         uint32_t uidValidity, s3boxDbError_t *error) {

  create_t at = {.user = user, .name = name, .id = id,
                 .uidValidity = uidValidity};
  return inTask(createBody, &at, error, "db create");
}

typedef struct {
  const char *user, *from, *to;
  char separator;
} rename_t;

static int renameBody(tx_t *tx, PGconn *conn, void *raw) {

  rename_t *at = raw;
  long keep = (long)strlen(at->from) + 1;
  char separatorText[2] = {at->separator, '\0'};
  const char *separator = separatorText;

  /* typed: CockroachDB infers `$1 || substr(name, $2)` as NULL */
  sql_t query = SQL`update mailboxes
                    set name = ${at->to}::text ||
                               substr(name, ${keep}::int)
                    where user_name = ${at->user}
                      and (name = ${at->from}
                           or substr(name, 1, ${keep}) =
                              ${at->from}::text || ${separator}::text)`;

  defer query.release();

  return run(tx, conn, &query) < 0 ? -1 : 1;
}

int s3boxDbMailboxRename(const char *user, const char *from, const char *to,
                         char separator, s3boxDbError_t *error) {

  rename_t at = {.user = user, .from = from, .to = to,
                 .separator = separator};
  int answer = inTask(renameBody, &at, error, "db rename");

  /* unique_violation: a mailbox by the new name is there already */
  if (answer < 0 && strcmp(error->state, "23505") == 0)
    return 0;

  return answer;
}

typedef struct {
  const char *id;
  PGresult *purged;
} delete_t;

static int deleteBody(tx_t *tx, PGconn *conn, void *raw) {

  delete_t *at = raw;
  /* from the mailbox's rows to their blobs, by key: `guid in (...)` had
     CockroachDB read all of blobs, in the way of every save */
  sql_t blobs = SQL`delete from blobs
                    using (select distinct e.guid from messages e
                           where e.mailbox_id = ${at->id}::uuid
                             and not exists (
                               select 1 from messages m
                               where m.guid = e.guid
                                 and m.mailbox_id <> ${at->id}::uuid
                                 and not m.expunged)) as gone
                    where blobs.guid = gone.guid
                    returning encode(blobs.guid, 'hex')`;
  sql_t box = SQL`delete from mailboxes where id = ${at->id}::uuid`;

  defer blobs.release();
  defer box.release();

  drop(&at->purged);
  at->purged = ask(tx, conn, &blobs);

  if (at->purged == NULL)
    return -1;

  return run(tx, conn, &box);
}

typedef struct {
  const char *id;
  long deleted;
} drain_t;

/** Up to PUSH_ROWS rows of a mailbox that is going, in one transaction. */
static int drainBody(tx_t *tx, PGconn *conn, void *raw) {

  drain_t *at = raw;
  long limit = PUSH_ROWS;
  /* only the expunged: a live row keeps its blob, which needs the last
     step to see it */
  sql_t query = SQL`delete from messages
                    where mailbox_id = ${at->id}::uuid
                      and uid in (select uid from messages
                                  where mailbox_id = ${at->id}::uuid
                                    and expunged
                                  limit ${limit})`;

  defer query.release();

  PGresult *result = ask(tx, conn, &query);

  if (result == NULL)
    return -1;

  at->deleted = strtol(PQcmdTuples(result), NULL, 10);
  return 0;
}

PGresult *s3boxDbMailboxDelete(const char *id, s3boxDbError_t *error) {

  delete_t at = {.id = id};
  drain_t drain = {.id = id};

  /* the tombstones first, a thousand at a time: one cascade over all of
     them is one huge transaction (see PUSH_ROWS) */
  do {
    if (inTask(drainBody, &drain, error, "db delete") < 0)
      return NULL;
  } while (drain.deleted >= PUSH_ROWS);

  if (inTask(deleteBody, &at, error, "db delete") < 0) {
    drop(&at.purged);
    return NULL;
  }

  changed(id);
  return at.purged;
}

typedef struct {
  const char *id;
  uint32_t uidValidity, minNextUid;
  uint64_t minHighestModseq;
} update_t;

static int updateBody(tx_t *tx, PGconn *conn, void *raw) {

  update_t *at = raw;
  long validity = (long)at->uidValidity;
  long next = (long)at->minNextUid;
  long modseq = (long)at->minHighestModseq;
  sql_t query = SQL`update mailboxes
                    set uid_validity = case when ${validity} > 0
                                       then ${validity} else uid_validity end,
                        next_uid = greatest(next_uid, ${next}),
                        highest_modseq = greatest(highest_modseq, ${modseq})
                    where id = ${at->id}::uuid`;

  defer query.release();

  return run(tx, conn, &query);
}

int s3boxDbMailboxUpdate(const char *id, uint32_t uidValidity,
                         uint32_t minNextUid, uint64_t minHighestModseq,
                         s3boxDbError_t *error) {

  update_t at = {.id = id, .uidValidity = uidValidity,
                 .minNextUid = minNextUid,
                 .minHighestModseq = minHighestModseq};
  int ret = inTask(updateBody, &at, error, "db update");

  if (ret >= 0)
    changed(id);
  return ret;
}

typedef struct {
  const char *id;
  uint64_t floor;
} lift_t;

static int liftBody(tx_t *tx, PGconn *conn, void *raw) {

  lift_t *at = raw;
  long floor = (long)at->floor;
  long step = S3BOX_MODSEQ_STEP;
  sql_t box = SQL`update mailboxes
                  set highest_modseq = greatest(highest_modseq, ${floor}) +
                                       ${step}
                  where id = ${at->id}::uuid
                  returning highest_modseq`;

  defer box.release();

  PGresult *lifted = ask(tx, conn, &box);

  if (lifted == NULL)
    return -1;

  if (PQntuples(lifted) == 0)
    return 0;

  long modseq = (long)number(lifted, 0, 0);
  sql_t rows = SQL`update messages set modseq = ${modseq}
                   where mailbox_id = ${at->id}::uuid and not expunged`;

  defer rows.release();

  return run(tx, conn, &rows);
}

int s3boxDbLift(const char *id, uint64_t floor, s3boxDbError_t *error) {

  lift_t at = {.id = id, .floor = floor};
  int ret = inTask(liftBody, &at, error, "db lift");

  if (ret >= 0)
    changed(id);
  return ret;
}

/* ------------------------------------------------------------ messages */

typedef struct {
  const char *id;
  const s3boxDbNew_t *messages;
  size_t count;
  uint32_t firstUid, uidValidity;
  /* the messages got the uids they asked for */
  bool ownUids;
} append_t;

/** Values as one text, separated: what unnest takes apart again. */
typedef char[] column_t;

static bool columnAdd(column_t *column, size_t index, char separator,
                      const char *value) {

  bool fits = true;

  /* by place, not by length: an empty value keeps its place too */
  if (index > 0)
    fits = column->push(separator);

  for (const char *at = value; fits && *at != '\0'; ++at)
    fits = column->push(*at);

  return fits;
}

static bool columnNumber(column_t *column, size_t index, long long value) {

  char digits[24];
  text_t number = TEXT`${value}`;

  number.into(digits, sizeof digits);
  return columnAdd(column, index, ',', digits);
}

/** The text of a column, ended: the database gets it from here. */
static bool columnEnd(column_t *column) {

  if (!column->push('\0'))
    return false;

  column->count--;
  return true;
}

/* keywords may hold commas - IMAP lets them - but never a control char */
#define KEYWORD_SEPARATOR '\x1f'

/** The messages of a save as columns, lists the database takes apart. */
typedef struct {
  column_t guids, flags, keywords, received, saved, sizes, copies, uids;
  char separator[2];
} columns_t;

/* by pointer: a defer then gives back what the columns hold when the block
   ends, not the empty ones it saw where it stood */
static void columns_t.release(columns_t *self) {
  self->guids.release();
  self->flags.release();
  self->keywords.release();
  self->received.release();
  self->saved.release();
  self->sizes.release();
  self->copies.release();
  self->uids.release();
}

static bool columnsOf(const append_t *at, columns_t *c) {

  bool fits = true;

  c->separator[0] = KEYWORD_SEPARATOR;
  c->separator[1] = '\0';

  for (size_t i = 0; fits && i < at->count; ++i) {

    const s3boxDbNew_t *message = &at->messages[i];

    fits = columnAdd(&c->guids, i, ',', message->guid) &&
           columnNumber(&c->flags, i, (long long)message->flags) &&
           columnAdd(&c->keywords, i, KEYWORD_SEPARATOR,
                     message->keywords ?: "") &&
           columnNumber(&c->received, i, (long long)message->receivedAt) &&
           columnNumber(&c->saved, i, (long long)message->savedAt) &&
           columnNumber(&c->sizes, i, (long long)message->size) &&
           columnAdd(&c->copies, i, ',', message->copy ? "t" : "f") &&
           columnNumber(&c->uids, i, (long long)message->uid);
  }

  return fits && columnEnd(&c->guids) && columnEnd(&c->flags) &&
         columnEnd(&c->keywords) && columnEnd(&c->received) &&
         columnEnd(&c->saved) && columnEnd(&c->sizes) &&
         columnEnd(&c->copies) && columnEnd(&c->uids);
}

/** The rows of a save, from its columns: n, guid, flags, keywords, ... */
#define ROWS(c)                                                               \
  SQL`select n, guid, f::int8 as flags, coalesce(k, '') as keywords,         \
             r::int8 as received, s::int8 as saved, z::int8 as size,         \
             c = 't' as copy, u::int8 as uid                                  \
      from unnest(string_to_array(${(c)->guids.items}, ','),                 \
                  string_to_array(${(c)->flags.items}, ','),                 \
                  string_to_array(${(c)->keywords.items}, ${(c)->separator}), \
                  string_to_array(${(c)->received.items}, ','),              \
                  string_to_array(${(c)->saved.items}, ','),                 \
                  string_to_array(${(c)->sizes.items}, ','),                 \
                  string_to_array(${(c)->copies.items}, ','),                \
                  string_to_array(${(c)->uids.items}, ','))                  \
           with ordinality as m(guid, f, k, r, s, z, c, u, n)`

static void outOfUids(tx_t *tx) {
  failWith(tx->error, "",
           "the mailbox has used up its uids: s3box-janitor renumbers it");
}

/** Whether an earlier attempt saved them already: 1 if its first uid holds
    the first message, 0 if not, -1 on error. */
static int savedBefore(tx_t *tx, PGconn *conn, const append_t *at) {

  long earlier = (long)at->firstUid;
  const char *guid = at->messages[0].guid;
  sql_t done = SQL`select count(*) from messages
                   where mailbox_id = ${at->id}::uuid and uid = ${earlier}
                     and guid = decode(${guid}, 'hex')`;

  defer done.release();

  PGresult *result = ask(tx, conn, &done);

  if (result == NULL)
    return -1;

  return number(result, 0, 0) > 0;
}

/** Whether every message asks for a uid, in order. */
static bool askedInOrder(const append_t *at) {

  if (at->count == 0)
    return false;

  for (size_t i = 0; i < at->count; ++i)
    if (at->messages[i].uid == 0 ||
        (i > 0 && at->messages[i].uid <= at->messages[i - 1].uid))
      return false;

  return true;
}

/**
 * The uids of a save, and the modseq: the ones asked for, if all ask and in
 * order, taken when nothing at or past the first of them has been given
 * out; the next ones otherwise. A row of the first uid, the modseq and the
 * uid_validity - none when the mailbox is gone - or NULL on error.
 */
static PGresult *reserveUids(tx_t *tx, PGconn *conn, append_t *at) {

  long count = (long)at->count;
  long step = S3BOX_MODSEQ_STEP;

  at->ownUids = false;

  if (askedInOrder(at)) {

    long low = (long)at->messages[0].uid;
    long high = (long)at->messages[at->count - 1].uid;
    sql_t claim = SQL`update mailboxes
                      set next_uid = ${high} + 1,
                          highest_modseq = highest_modseq + ${step}
                      where id = ${at->id}::uuid and next_uid <= ${low}
                      returning ${low}::int8, highest_modseq, uid_validity`;

    defer claim.release();

    PGresult *claimed = ask(tx, conn, &claim);

    if (claimed == NULL)
      return NULL;

    if (PQntuples(claimed) > 0) {
      at->ownUids = true;
      return claimed;
    }

    PQclear(claimed);
  }

  sql_t reserve = SQL`update mailboxes
                      set next_uid = next_uid + ${count},
                          highest_modseq = highest_modseq + ${step}
                      where id = ${at->id}::uuid
                      returning next_uid - ${count}, highest_modseq,
                                uid_validity`;

  defer reserve.release();

  return ask(tx, conn, &reserve);
}

/**
 * Every message of a save in one transaction of five statements, whatever
 * their number: the columns go as lists and come apart again in the
 * database (unnest), so an import of thousands is not thousands of round
 * trips. A copy is of a blob that has to be there when the transaction
 * commits - serializable, so a purge of it and the copy cannot both win.
 *
 * The mailbox row first: every save to the mailbox queues on it - IMAP
 * wants uids to grow in the order they become visible, so one mailbox takes
 * one save at a time - and CockroachDB lets a transaction whose first
 * statement takes the lock wait for it in line rather than start over.
 * Tried and measured worse under eight sessions saving into one mailbox:
 * the lock taken last, and the uids reserved and the rows inserted in one
 * implicit statement, which CockroachDB kept retrying.
 */
static int appendBody(tx_t *tx, PGconn *conn, void *raw) {

  append_t *at = raw;
  long count = (long)at->count;
  long now = (long)time(NULL);

  /* the attempt before may have saved them already */
  if (tx->unsure && at->firstUid != 0) {

    int saved = savedBefore(tx, conn, at);

    if (saved != 0)
      return saved > 0 ? 0 : -1;
  }

  PGresult *reserved = reserveUids(tx, conn, at);

  if (reserved == NULL)
    return -1;

  if (PQntuples(reserved) == 0) {
    failWith(tx->error, "", "ENOENT: the mailbox is gone");
    return -1;
  }

  long first = (long)number(reserved, 0, 0);
  long modseq = (long)number(reserved, 0, 1);

  /* IMAP's uids are 32 bits and never used twice: past the last one only
     a new uid_validity helps, which the janitor gives a mailbox long before
     (S3BOX_RENUMBER_AT). Should it not have, refuse - a uid that wrapped
     would be another message's. */
  if (first + count - 1 > (long)S3BOX_UID_MAX) {
    outOfUids(tx);
    return -1;
  }

  at->firstUid = (uint32_t)first;
  at->uidValidity = (uint32_t)number(reserved, 0, 2);

  columns_t c;

  defer c.release();

  if (!columnsOf(at, &c)) {
    failWith(tx->error, "", "out of memory");
    return -1;
  }

  bool own = at->ownUids;
  sql_t rows = ROWS(&c);
  sql_t check = SQL`select count(*) from (${&rows}) m
                    where m.copy
                      and not exists (select 1 from blobs b
                                      where b.guid = decode(m.guid, 'hex'))`;
  sql_t blobs = SQL`insert into blobs (guid, size, created_at)
                    select decode(m.guid, 'hex'), m.size, ${now}
                    from (${&rows}) m where not m.copy
                    on conflict do nothing`;
  sql_t messages = SQL`insert into messages
                         (mailbox_id, uid, guid, flags, keywords, modseq,
                          received_at, saved_at, size)
                       select ${at->id}::uuid,
                              case when ${own} then m.uid
                                   else ${first} + m.n - 1 end,
                              decode(m.guid, 'hex'), m.flags, m.keywords,
                              ${modseq}, m.received, m.saved, m.size
                       from (${&rows}) m`;

  defer rows.release();
  defer check.release();
  defer blobs.release();
  defer messages.release();

  PGresult *missing = ask(tx, conn, &check);

  if (missing == NULL)
    return -1;

  if (number(missing, 0, 0) > 0) {
    failWith(tx->error, "", "ENOENT: the message copied is gone");
    return -1;
  }

  if (run(tx, conn, &blobs) < 0 || run(tx, conn, &messages) < 0)
    return -1;

  return 0;
}

int s3boxDbAppend(const char *id, const s3boxDbNew_t *messages, size_t count,
                  uint32_t *firstUid, uint32_t *uidValidity,
                  s3boxDbError_t *error) {

  append_t at = {.id = id, .messages = messages, .count = count};

  if (inTask(appendBody, &at, error, "db append") < 0)
    return -1;

  changed(id);
  *firstUid = at.ownUids ? 0 : at.firstUid;
  *uidValidity = at.uidValidity;
  return 0;
}

typedef struct {
  const char *id;
  const s3boxDbChange_t *changes;
  size_t count;
  long modseq;   /* the one this transaction wrote, 0 if the mailbox went */
  bool expunged; /* whether it expunged anything */
} push_t;

/**
 * Messages per push transaction. Past a few thousand rows CockroachDB keeps
 * a transaction's locks as ranges, and whatever touches those rows next waits
 * while they are resolved: ten thousand rows in one took over a minute to
 * delete afterwards, three thousand a second.
 */
#define PUSH_ROWS 1000

/** Whether two changes are the same but for their uids. */
static bool sameChange(const s3boxDbChange_t *a, const s3boxDbChange_t *b) {
  return a->kind == b->kind && a->addFlags == b->addFlags &&
         a->removeFlags == b->removeFlags &&
         (a->keyword == b->keyword ||
          (a->keyword != NULL && b->keyword != NULL &&
           strcmp(a->keyword, b->keyword) == 0));
}

/** One change, to the messages whose uids `ranges` holds. */
static int pushOne(tx_t *tx, PGconn *conn, const char *id,
                   const s3boxDbChange_t *change, long modseq,
                   const sql_t *ranges) {

  match (change->kind) {

  case S3BOX_CHANGE_FLAGS: {
    long add = (long)change->addFlags;
    long remove = (long)change->removeFlags;
    sql_t query = SQL`update messages
                      set flags = (flags | ${add}::int) & ~${remove}::int,
                          modseq = ${modseq}
                      from ${ranges}
                      where mailbox_id = ${id}::uuid
                        and uid = r.u
                        and not expunged
                        and flags <> ((flags | ${add}::int) & ~${remove}::int)`;
    defer query.release();
    return run(tx, conn, &query);
  }

  case S3BOX_CHANGE_KEYWORD_ADD: {
    sql_t query = SQL`update messages
                      set keywords = ltrim(keywords || ' ' ||
                                           ${change->keyword}::text),
                          modseq = ${modseq}
                      from ${ranges}
                      where mailbox_id = ${id}::uuid
                        and uid = r.u
                        and not expunged
                        and not (${change->keyword}::text =
                                 any (string_to_array(keywords, ' ')))`;
    defer query.release();
    return run(tx, conn, &query);
  }

  case S3BOX_CHANGE_KEYWORD_REMOVE: {
    sql_t query = SQL`update messages
                      set keywords = array_to_string(
                            array_remove(string_to_array(keywords, ' '),
                                         ${change->keyword}::text), ' '),
                          modseq = ${modseq}
                      from ${ranges}
                      where mailbox_id = ${id}::uuid
                        and uid = r.u
                        and not expunged
                        and ${change->keyword}::text =
                            any (string_to_array(keywords, ' '))`;
    defer query.release();
    return run(tx, conn, &query);
  }

  case S3BOX_CHANGE_EXPUNGE: {
    long now = (long)time(NULL);
    sql_t query = SQL`update messages
                      set expunged = true, modseq = ${modseq},
                          expunged_at = ${now}
                      from ${ranges}
                      where mailbox_id = ${id}::uuid
                        and uid = r.u
                        and not expunged`;
    defer query.release();
    return run(tx, conn, &query);
  }
  }

  return -1;
}

static int pushBody(tx_t *tx, PGconn *conn, void *raw) {

  push_t *at = raw;
  long step = S3BOX_MODSEQ_STEP;
  bool expunged = false;
  sql_t next = SQL`update mailboxes set highest_modseq = highest_modseq + ${step}
                   where id = ${at->id}::uuid returning highest_modseq`;

  defer next.release();

  at->modseq = 0;

  PGresult *moved = ask(tx, conn, &next);

  if (moved == NULL)
    return -1;

  /* the mailbox went; its messages with it, so nothing is left to change */
  if (PQntuples(moved) == 0)
    return 0;

  long modseq = (long)number(moved, 0, 0);

  /* changes in a row that differ only in their uids are one statement:
     their ranges go as two lists and come apart again in the database.
     Order is kept - a later run may undo an earlier one. */
  for (size_t i = 0; i < at->count;) {

    const s3boxDbChange_t *change = &at->changes[i];
    column_t uids;
    size_t end = i, n = 0;
    bool fits = true;

    defer uids.release();

    for (; end < at->count && sameChange(change, &at->changes[end]); ++end)
      for (uint64_t uid = at->changes[end].uid1;
           fits && uid <= at->changes[end].uid2; ++uid)
        fits = columnNumber(&uids, n++, (long long)uid);

    if (!fits || !columnEnd(&uids)) {
      failWith(tx->error, "", "out of memory");
      return -1;
    }

    /* uids, not ranges: one lookup by key each */
    const char *list = uids.items;
    sql_t ranges = SQL`(select unnest(string_to_array(${list}, ','))::int8
                          as u) as r`;

    defer ranges.release();

    if (pushOne(tx, conn, at->id, change, modseq, &ranges) < 0)
      return -1;

    expunged = expunged || change->kind == S3BOX_CHANGE_EXPUNGE;
    i = end;
  }

  at->modseq = modseq;
  at->expunged = expunged;
  return 0;
}

typedef struct {
  const char *id;
  long from, to;
  PGresult *purged;
} purge_t;

/** Blobs the push expunged the last row of: rows deleted, guids back. */
static int purgeBody(tx_t *tx, PGconn *conn, void *raw) {

  purge_t *at = raw;
  /* from the rows just expunged to their blobs, by key: `guid in (...)`
     had CockroachDB read all of blobs, in the way of every save anywhere -
     under load a conflict that never ended */
  sql_t purge = SQL`delete from blobs
                    using (select distinct e.guid from messages e
                           where e.mailbox_id = ${at->id}::uuid
                             and e.modseq between ${at->from} and ${at->to}
                             and e.expunged
                             and not exists (
                               select 1 from messages m
                               where m.guid = e.guid and not m.expunged))
                          as gone
                    where blobs.guid = gone.guid
                    returning encode(blobs.guid, 'hex')`;

  defer purge.release();

  drop(&at->purged);
  at->purged = ask(tx, conn, &purge);
  return at->purged != NULL ? 0 : -1;
}

int s3boxDbPush(const char *id, const s3boxDbChange_t *changes, size_t count,
                PGresult **purged, s3boxDbError_t *error) {

  purge_t purge = {.id = id};
  bool expunged = false;

  *purged = NULL;

  /* in transactions of at most PUSH_ROWS messages, each its own modseq: a
     push that stops half way leaves the rest in the index, pushed again at
     the next sync - every change is one that may be made twice */
  for (size_t i = 0; i < count;) {

    push_t at = {.id = id, .changes = changes + i};
    size_t rows = 0;

    while (i + at.count < count && rows < PUSH_ROWS) {
      rows += changes[i + at.count].uid2 - changes[i + at.count].uid1 + 1;
      at.count++;
    }

    if (inTask(pushBody, &at, error, "db push") < 0) {
      if (purge.from != 0)
        changed(id); /* what went through before counts */
      return -1;
    }

    if (at.modseq == 0)
      return 0; /* the mailbox went, and its messages with it */

    if (purge.from == 0)
      purge.from = at.modseq;
    purge.to = at.modseq;
    expunged = expunged || at.expunged;
    i += at.count;
  }

  if (purge.from != 0)
    changed(id);

  /* modseqs between these that are other hosts' are purged as well, which
     does no harm: a blob goes only with no live row left. Should this fail,
     the rows stay for the janitor - the push itself went through */
  if (expunged && inTask(purgeBody, &purge, error, "db purge") < 0) {
    drop(&purge.purged);
    error->why[0] = '\0';
    error->state[0] = '\0';
  }

  *purged = purge.purged;
  return 0;
}

typedef struct {
  const char *id;
  long since;
  s3boxDbMailbox_t *mailbox;
  PGresult *rows;
  bool gone;
} pull_t;

static int pullBody(tx_t *tx, PGconn *conn, void *raw) {

  pull_t *at = raw;
  sql_t box = SQL`select id::text, uid_validity, next_uid, highest_modseq, purged_modseq
                  from mailboxes where id = ${at->id}::uuid`;
  sql_t rows = SQL`select uid, encode(guid, 'hex'), flags, keywords, modseq,
                          expunged, received_at, saved_at, size
                   from messages
                   where mailbox_id = ${at->id}::uuid
                     and modseq > ${at->since}
                     and (${at->since} > 0 or not expunged)
                   order by uid`;

  defer box.release();
  defer rows.release();

  drop(&at->rows);

  PGresult *mailbox = ask(tx, conn, &box);

  if (mailbox == NULL)
    return -1;

  at->gone = PQntuples(mailbox) == 0;

  if (at->gone)
    return 0;

  readMailbox(mailbox, 0, at->mailbox);
  at->rows = ask(tx, conn, &rows);
  return at->rows != NULL ? 0 : -1;
}

int s3boxDbPull(const char *id, uint64_t since, s3boxDbMailbox_t *mailbox,
                PGresult **rows, s3boxDbError_t *error) {

  pull_t at = {.id = id, .since = (long)since, .mailbox = mailbox};

  *rows = NULL;

  if (inTask(pullBody, &at, error, "db pull") < 0) {
    drop(&at.rows);
    return -1;
  }

  if (at.gone)
    return 0;

  *rows = at.rows;
  return 1;
}

/* ----------------------------------------------------------------- dict */

typedef struct {
  const char *owner, *key, *prefix;
  PGresult *rows;
} dictRead_t;

static int dictGetBody(tx_t *tx, PGconn *conn, void *raw) {

  dictRead_t *at = raw;
  sql_t query = SQL`select value from dict
                    where owner = ${at->owner} and key = ${at->key}`;

  defer query.release();

  drop(&at->rows);
  at->rows = ask(tx, conn, &query);
  return at->rows != NULL ? 0 : -1;
}

PGresult *s3boxDbDictGet(const char *owner, const char *key,
                         s3boxDbError_t *error) {

  dictRead_t at = {.owner = owner, .key = key};

  if (inTask(dictGetBody, &at, error, "db dict get") < 0) {
    drop(&at.rows);
    return NULL;
  }

  return at.rows;
}

static int dictIterBody(tx_t *tx, PGconn *conn, void *raw) {

  dictRead_t *at = raw;
  long length = (long)strlen(at->prefix);
  sql_t query = SQL`select key, value from dict
                    where owner = ${at->owner}
                      and substr(key, 1, ${length}::int) = ${at->prefix}
                    order by key`;

  defer query.release();

  drop(&at->rows);
  at->rows = ask(tx, conn, &query);
  return at->rows != NULL ? 0 : -1;
}

PGresult *s3boxDbDictIter(const char *owner, const char *prefix,
                          s3boxDbError_t *error) {

  dictRead_t at = {.owner = owner, .prefix = prefix};

  if (inTask(dictIterBody, &at, error, "db dict iterate") < 0) {
    drop(&at.rows);
    return NULL;
  }

  return at.rows;
}

typedef struct {
  const s3boxDbDictChange_t *changes;
  size_t count;
  bool notFound;
} dictApply_t;

/** One change of a dict commit: 1 if it found its key, 0 if not, -1. */
static int dictOne(tx_t *tx, PGconn *conn, const s3boxDbDictChange_t *change) {

  match (change->kind) {

  case S3BOX_DICT_SET: {
    sql_t query = SQL`insert into dict (owner, key, value)
                      values (${change->owner}, ${change->key},
                              ${change->value})
                      on conflict (owner, key)
                      do update set value = excluded.value`;
    defer query.release();
    return run(tx, conn, &query) < 0 ? -1 : 1;
  }

  case S3BOX_DICT_UNSET: {
    sql_t query = SQL`delete from dict
                      where owner = ${change->owner}
                        and key = ${change->key}`;
    defer query.release();
    return run(tx, conn, &query) < 0 ? -1 : 1;
  }

  case S3BOX_DICT_INC: {
    long diff = (long)change->diff;
    sql_t query = SQL`update dict
                      set value = (value::int8 + ${diff})::text
                      where owner = ${change->owner}
                        and key = ${change->key}
                      returning 1`;
    defer query.release();

    PGresult *result = ask(tx, conn, &query);

    if (result == NULL)
      return -1;

    return PQntuples(result) > 0;
  }
  }

  return -1;
}

static int dictApplyBody(tx_t *tx, PGconn *conn, void *raw) {

  dictApply_t *at = raw;

  at->notFound = false;

  for (size_t i = 0; i < at->count; ++i) {

    int found = dictOne(tx, conn, &at->changes[i]);

    if (found < 0)
      return -1;

    if (found == 0)
      at->notFound = true;
  }

  return 0;
}

int s3boxDbDictApply(const s3boxDbDictChange_t *changes, size_t count,
                     s3boxDbError_t *error) {

  dictApply_t at = {.changes = changes, .count = count};

  if (inTask(dictApplyBody, &at, error, "db dict commit") < 0)
    return -1;

  return at.notFound ? 0 : 1;
}

/* ------------------------------------------------------------------ acls */

typedef struct {
  const char *user, *name, *content;
  long version;
  PGresult *rows;
  bool applied;
} acl_t;

static int aclGetBody(tx_t *tx, PGconn *conn, void *raw) {

  acl_t *at = raw;
  sql_t query = at->name != NULL
                    ? SQL`select name, content, version from acls
                          where user_name = ${at->user}
                            and name = ${at->name}`
                    : SQL`select name, content, version from acls
                          where user_name = ${at->user} order by name`;

  defer query.release();

  drop(&at->rows);
  at->rows = ask(tx, conn, &query);
  return at->rows != NULL ? 0 : -1;
}

PGresult *s3boxDbAcls(const char *user, const char *name,
                      s3boxDbError_t *error) {

  acl_t at = {.user = user, .name = name};

  if (inTask(aclGetBody, &at, error, "db acl") < 0) {
    drop(&at.rows);
    return NULL;
  }

  return at.rows;
}

static int aclPutBody(tx_t *tx, PGconn *conn, void *raw) {

  acl_t *at = raw;
  sql_t query = at->version == 0
                    ? SQL`insert into acls (user_name, name, content, version)
                          values (${at->user}, ${at->name}, ${at->content}, 1)
                          on conflict do nothing
                          returning 1`
                    : SQL`update acls
                          set content = ${at->content}, version = version + 1
                          where user_name = ${at->user} and name = ${at->name}
                            and version = ${at->version}
                          returning 1`;

  defer query.release();

  PGresult *result = ask(tx, conn, &query);

  if (result == NULL)
    return -1;

  at->applied = PQntuples(result) > 0;
  return 0;
}

int s3boxDbAclPut(const char *user, const char *name, const char *content,
                  uint64_t version, s3boxDbError_t *error) {

  acl_t at = {.user = user, .name = name, .content = content,
              .version = (long)version};

  if (inTask(aclPutBody, &at, error, "db acl update") < 0)
    return -1;

  return at.applied ? 1 : 0;
}
