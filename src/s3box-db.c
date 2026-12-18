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

#include <stdio.h>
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

static char *conninfo;
static PGconn *connection;

void s3boxDbConfigure(const char *text) {

  if (conninfo != NULL && strcmp(conninfo, text) == 0)
    return;

  free(conninfo);

  /* a host that does not answer fails the login, not hangs it */
  if (strstr(text, "connect_timeout") == NULL) {
    size_t room = strlen(text) + sizeof " connect_timeout=10";
    conninfo = malloc(room);
    if (conninfo != NULL)
      snprintf(conninfo, room, "%s connect_timeout=10", text);
  } else {
    conninfo = strdup(text);
  }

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

static void failWith(s3boxDbError_t *error, const char *state,
                     const char *why) {

  size_t length;

  snprintf(error->state, sizeof error->state, "%s", state);
  snprintf(error->why, sizeof error->why, "%s", why);

  /* libpq ends its messages with a newline, which an error line should not */
  length = strlen(error->why);
  while (length > 0 && (error->why[length - 1] == '\n' ||
                        error->why[length - 1] == ' '))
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
      if (result != NULL)
        PQclear(result);
      closeTask(NULL);
      return -1;
    }

    PQclear(result);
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

    failWith(tx->error, state != NULL ? state : "",
             PQresultErrorMessage(result));
    tx->retry = state != NULL && strcmp(state, "40001") == 0;
    PQclear(result);
    return NULL;
  }

  return result;
}

/** A statement whose rows nobody wants. */
static int run(tx_t *tx, PGconn *conn, const sql_t *query) {

  PGresult *result = ask(tx, conn, query);

  if (result == NULL)
    return -1;

  PQclear(result);
  return 0;
}

static int plain(tx_t *tx, PGconn *conn, const char *text) {

  PGresult *result = conn.query(text);

  if (result == NULL) {
    failWith(tx->error, "", PQerrorMessage(conn));
    closeTask(NULL);
    tx->retry = true;
    tx->lost = true;
    return -1;
  }

  if (meta_pgFailed(result)) {
    const char *state = PQresultErrorField(result, PG_DIAG_SQLSTATE);
    failWith(tx->error, state != NULL ? state : "",
             PQresultErrorMessage(result));
    tx->retry = state != NULL && strcmp(state, "40001") == 0;
    PQclear(result);
    return -1;
  }

  PQclear(result);
  return 0;
}

/** BEGIN, the body, COMMIT; again from the start when that is the answer. */
static int transact(body_t body, void *context, s3boxDbError_t *error,
                    int *attempts) {

  bool unsure = false;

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

    if (plain(&tx, conn, "BEGIN ISOLATION LEVEL SERIALIZABLE") < 0) {
      if (tx.retry)
        continue;
      return -1;
    }

    answer = body(&tx, conn, context);

    if (answer >= 0) {

      if (plain(&tx, conn, "COMMIT") == 0)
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
      plain(&quiet, connection, "ROLLBACK");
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

  snprintf(mailbox->id, sizeof mailbox->id, "%s",
           PQgetvalue(result, row, 0));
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
  PGresult *result;
  int found;

  if (at->id != NULL) {
    sql_t query = SQL`select id::text, uid_validity, next_uid,
                             highest_modseq, purged_modseq
                      from mailboxes where id = ${at->id}::uuid`;
    result = ask(tx, conn, &query);
  } else {
    sql_t query = SQL`select id::text, uid_validity, next_uid,
                             highest_modseq, purged_modseq
                      from mailboxes
                      where user_name = ${at->user} and name = ${at->name}`;
    result = ask(tx, conn, &query);
  }

  if (result == NULL)
    return -1;

  found = PQntuples(result) > 0;

  if (found)
    readMailbox(result, 0, at->mailbox);

  PQclear(result);
  return found;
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
  PGresult *result;
  int found;

  if (at->counts) {
    /* 8: MAIL_SEEN. The rows of one mailbox are next to each other in the
       primary key: one range scanned, nothing sent but two numbers. */
    sql_t query = SQL`select m.id::text, m.uid_validity, m.next_uid,
                             m.highest_modseq, m.purged_modseq,
                             c.messages, c.unseen
                      from mailboxes m,
                           lateral (select count(*) as messages,
                                           count(*) filter (
                                             where flags & 8 = 0) as unseen
                                    from messages
                                    where mailbox_id = m.id
                                      and not expunged) c
                      where m.user_name = ${at->user}
                        and m.name = ${at->name}`;
    result = ask(tx, conn, &query);
  } else {
    sql_t query = SQL`select id::text, uid_validity, next_uid,
                             highest_modseq, purged_modseq, 0, 0
                      from mailboxes
                      where user_name = ${at->user} and name = ${at->name}`;
    result = ask(tx, conn, &query);
  }

  if (result == NULL)
    return -1;

  found = PQntuples(result) > 0;

  if (found) {
    readMailbox(result, 0, at->mailbox);
    at->messages = (uint32_t)number(result, 0, 5);
    at->unseen = (uint32_t)number(result, 0, 6);
  }

  PQclear(result);
  return found;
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

  if (at->rows != NULL) {
    PQclear(at->rows);
    at->rows = NULL;
  }

  at->rows = ask(tx, conn, &query);
  return at->rows != NULL ? 0 : -1;
}

PGresult *s3boxDbMailboxes(const char *user, s3boxDbError_t *error) {

  list_t at = {.user = user};

  if (inTask(listBody, &at, error, "db mailboxes") < 0) {
    if (at.rows != NULL)
      PQclear(at.rows);
    return NULL;
  }

  return at.rows;
}

/* -------------------------------------------------------- subscriptions */

static int subscriptionsBody(tx_t *tx, PGconn *conn, void *raw) {

  list_t *at = raw;
  sql_t query = SQL`select name from subscriptions
                    where user_name = ${at->user} order by name`;

  if (at->rows != NULL) {
    PQclear(at->rows);
    at->rows = NULL;
  }

  at->rows = ask(tx, conn, &query);
  return at->rows != NULL ? 0 : -1;
}

PGresult *s3boxDbSubscriptions(const char *user, s3boxDbError_t *error) {

  list_t at = {.user = user};

  if (inTask(subscriptionsBody, &at, error, "db subscriptions") < 0) {
    if (at.rows != NULL)
      PQclear(at.rows);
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

  if (at->set) {
    sql_t query = SQL`insert into subscriptions (user_name, name)
                      values (${at->user}, ${at->name})
                      on conflict do nothing`;
    return run(tx, conn, &query);
  }

  sql_t query = SQL`delete from subscriptions
                    where user_name = ${at->user} and name = ${at->name}`;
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
  long validity;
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
  PGresult *result = ask(tx, conn, &count);
  int made;

  if (result == NULL)
    return -1;

  validity = asked > 0 ? asked : atol(PQgetvalue(result, 0, 0));
  PQclear(result);

  sql_t query = SQL`insert into mailboxes
                      (id, user_name, name, uid_validity, next_uid,
                       highest_modseq, created_at)
                    values (${at->id}::uuid, ${at->user}, ${at->name},
                            ${validity}, 1, 1, ${now})
                    on conflict (user_name, name) do nothing
                    returning id`;
  result = ask(tx, conn, &query);

  if (result == NULL)
    return -1;

  made = PQntuples(result) > 0;
  PQclear(result);
  return made;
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
  char below[1024];

  snprintf(below, sizeof below, "%s%c", at->from, at->separator);

  /* typed: CockroachDB infers `$1 || substr(name, $2)` as NULL */
  sql_t query = SQL`update mailboxes
                    set name = ${at->to}::text ||
                               substr(name, ${keep}::int)
                    where user_name = ${at->user}
                      and (name = ${at->from}
                           or substr(name, 1, ${keep}) = ${(const char *)below})`;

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

  if (at->purged != NULL) {
    PQclear(at->purged);
    at->purged = NULL;
  }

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
  PGresult *result = ask(tx, conn, &query);

  if (result == NULL)
    return -1;

  at->deleted = strtol(PQcmdTuples(result), NULL, 10);
  PQclear(result);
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
    if (at.purged != NULL)
      PQclear(at.purged);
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
  PGresult *result = ask(tx, conn, &box);
  long modseq;

  if (result == NULL)
    return -1;

  if (PQntuples(result) == 0) {
    PQclear(result);
    return 0;
  }

  modseq = (long)number(result, 0, 0);
  PQclear(result);

  sql_t rows = SQL`update messages set modseq = ${modseq}
                   where mailbox_id = ${at->id}::uuid and not expunged`;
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
typedef struct {
  char *text;
  size_t length, room;
  bool broke;
} columnText_t;

static void columnAdd(columnText_t *column, size_t index, char separator,
                      const char *value) {

  size_t length = strlen(value);
  size_t need = length + 2;

  if (column->broke)
    return;

  if (column->length + need > column->room) {

    size_t room = (column->room + need) * 2;
    char *grown = realloc(column->text, room);

    if (grown == NULL) {
      column->broke = true;
      return;
    }

    column->text = grown;
    column->room = room;
  }

  /* by place, not by length: an empty value keeps its place too */
  if (index > 0)
    column->text[column->length++] = separator;

  memcpy(column->text + column->length, value, length);
  column->length += length;
  column->text[column->length] = '\0';
}

static void columnNumber(columnText_t *column, size_t index,
                         long long value) {
  char text[24];
  snprintf(text, sizeof text, "%lld", value);
  columnAdd(column, index, ',', text);
}

/* keywords may hold commas - IMAP lets them - but never a control char */
#define KEYWORD_SEPARATOR '\x1f'

/** The messages of a save as columns, lists the database takes apart. */
typedef struct {
  columnText_t guids, flags, keywords, received, saved, sizes, copies, uids;
  char separator[2];
} columns_t;

static void columnsFree(columns_t *c) {
  free(c->guids.text);
  free(c->flags.text);
  free(c->keywords.text);
  free(c->received.text);
  free(c->saved.text);
  free(c->sizes.text);
  free(c->copies.text);
  free(c->uids.text);
}

static bool columnsOf(const append_t *at, columns_t *c) {

  memset(c, 0, sizeof *c);
  c->separator[0] = KEYWORD_SEPARATOR;

  for (size_t i = 0; i < at->count; ++i) {

    const s3boxDbNew_t *message = &at->messages[i];

    columnAdd(&c->guids, i, ',', message->guid);
    columnNumber(&c->flags, i, (long long)message->flags);
    columnAdd(&c->keywords, i, KEYWORD_SEPARATOR,
              message->keywords != NULL ? message->keywords : "");
    columnNumber(&c->received, i, (long long)message->receivedAt);
    columnNumber(&c->saved, i, (long long)message->savedAt);
    columnNumber(&c->sizes, i, (long long)message->size);
    columnAdd(&c->copies, i, ',', message->copy ? "t" : "f");
    columnNumber(&c->uids, i, (long long)message->uid);
  }

  return !(c->guids.broke || c->flags.broke || c->keywords.broke ||
           c->received.broke || c->saved.broke || c->sizes.broke ||
           c->copies.broke || c->uids.broke);
}

/** The rows of a save, from its columns: n, guid, flags, keywords, ... */
#define ROWS(c)                                                               \
  SQL`select n, guid, f::int8 as flags, coalesce(k, '') as keywords,         \
             r::int8 as received, s::int8 as saved, z::int8 as size,         \
             c = 't' as copy, u::int8 as uid                                  \
      from unnest(string_to_array(${(c)->guids.text}, ','),                  \
                  string_to_array(${(c)->flags.text}, ','),                  \
                  string_to_array(${(c)->keywords.text}, ${(c)->separator}), \
                  string_to_array(${(c)->received.text}, ','),               \
                  string_to_array(${(c)->saved.text}, ','),                  \
                  string_to_array(${(c)->sizes.text}, ','),                  \
                  string_to_array(${(c)->copies.text}, ','),                 \
                  string_to_array(${(c)->uids.text}, ','))                   \
           with ordinality as m(guid, f, k, r, s, z, c, u, n)`

static void outOfUids(tx_t *tx) {
  failWith(tx->error, "",
           "the mailbox has used up its uids: s3box-janitor renumbers it");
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
  long step = S3BOX_MODSEQ_STEP;
  sql_t reserve = SQL`update mailboxes
                      set next_uid = next_uid + ${count},
                          highest_modseq = highest_modseq + ${step}
                      where id = ${at->id}::uuid
                      returning next_uid - ${count}, highest_modseq,
                                uid_validity`;
  columns_t c;
  PGresult *result;
  long first, modseq, missing;
  int answer = -1;

  /* the attempt before may have saved them already: then its first uid
     holds the first message */
  if (tx->unsure && at->firstUid != 0) {

    long earlier = (long)at->firstUid;
    const char *guid = at->messages[0].guid;
    sql_t done = SQL`select count(*) from messages
                     where mailbox_id = ${at->id}::uuid and uid = ${earlier}
                       and guid = decode(${guid}, 'hex')`;
    long there;

    if ((result = ask(tx, conn, &done)) == NULL)
      return -1;

    there = (long)number(result, 0, 0);
    PQclear(result);

    if (there > 0)
      return 0;
  }

  /* the uids asked for, if all ask and in order: taken when nothing at or
     past the first of them has been given out */
  at->ownUids = false;
  {
    bool asked = at->count > 0;

    for (size_t i = 0; asked && i < at->count; ++i)
      asked = at->messages[i].uid != 0 &&
              (i == 0 || at->messages[i].uid > at->messages[i - 1].uid);

    if (asked) {

      long low = (long)at->messages[0].uid;
      long high = (long)at->messages[at->count - 1].uid;
      sql_t claim = SQL`update mailboxes
                        set next_uid = ${high} + 1,
                            highest_modseq = highest_modseq + ${step}
                        where id = ${at->id}::uuid and next_uid <= ${low}
                        returning ${low}::int8, highest_modseq, uid_validity`;

      if ((result = ask(tx, conn, &claim)) == NULL)
        return -1;

      if (PQntuples(result) > 0)
        at->ownUids = true;
      else
        PQclear(result);
    }
  }

  if (!at->ownUids && (result = ask(tx, conn, &reserve)) == NULL)
    return -1;

  if (PQntuples(result) == 0) {
    PQclear(result);
    failWith(tx->error, "", "ENOENT: the mailbox is gone");
    return -1;
  }

  first = (long)number(result, 0, 0);
  modseq = (long)number(result, 0, 1);

  /* IMAP's uids are 32 bits and never used twice: past the last one only
     a new uid_validity helps, which the janitor gives a mailbox long before
     (S3BOX_RENUMBER_AT). Should it not have, refuse - a uid that wrapped
     would be another message's. */
  if (first + count - 1 > (long)S3BOX_UID_MAX) {
    PQclear(result);
    outOfUids(tx);
    return -1;
  }

  at->firstUid = (uint32_t)first;
  at->uidValidity = (uint32_t)number(result, 0, 2);
  PQclear(result);

  if (!columnsOf(at, &c)) {
    failWith(tx->error, "", "out of memory");
    goto done;
  }

  {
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

    if ((result = ask(tx, conn, &check)) == NULL)
      goto done;
    missing = (long)number(result, 0, 0);
    PQclear(result);

    if (missing > 0) {
      failWith(tx->error, "", "ENOENT: the message copied is gone");
      goto done;
    }

    if (run(tx, conn, &blobs) < 0 || run(tx, conn, &messages) < 0)
      goto done;
  }

  answer = 0;

done:
  columnsFree(&c);
  return answer;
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

static int pushBody(tx_t *tx, PGconn *conn, void *raw) {

  push_t *at = raw;
  long step = S3BOX_MODSEQ_STEP;

  at->modseq = 0;
  sql_t next = SQL`update mailboxes set highest_modseq = highest_modseq + ${step}
                   where id = ${at->id}::uuid returning highest_modseq`;
  PGresult *result;
  long modseq;
  bool expunged = false;

  result = ask(tx, conn, &next);

  if (result == NULL)
    return -1;

  if (PQntuples(result) == 0) {
    /* the mailbox went; its messages with it, so nothing is left to change */
    PQclear(result);
    return 0;
  }

  modseq = (long)number(result, 0, 0);
  PQclear(result);

  /* changes in a row that differ only in their uids are one statement:
     their ranges go as two lists and come apart again in the database.
     Order is kept - a later run may undo an earlier one. */
  for (size_t i = 0; i < at->count;) {

    const s3boxDbChange_t *change = &at->changes[i];
    columnText_t uids = {0};
    size_t end = i, n = 0;
    int failed = 0;

    while (end < at->count && sameChange(change, &at->changes[end])) {
      for (uint64_t uid = at->changes[end].uid1;
           uid <= at->changes[end].uid2; ++uid)
        columnNumber(&uids, n++, (long long)uid);
      ++end;
    }

    if (uids.broke) {
      free(uids.text);
      failWith(tx->error, "", "out of memory");
      return -1;
    }

    /* uids, not ranges: one lookup by key each */
    const char *list = uids.text;
    sql_t ranges = SQL`(select unnest(string_to_array(${list}, ','))::int8
                          as u) as r`;

    switch (change->kind) {

    case S3BOX_CHANGE_FLAGS: {
      long add = (long)change->addFlags;
      long remove = (long)change->removeFlags;
      sql_t query = SQL`update messages
                        set flags = (flags | ${add}::int) & ~${remove}::int,
                            modseq = ${modseq}
                        from ${&ranges}
                        where mailbox_id = ${at->id}::uuid
                          and uid = r.u
                          and not expunged
                          and flags <> ((flags | ${add}::int) & ~${remove}::int)`;
      failed = run(tx, conn, &query);
      break;
    }

    case S3BOX_CHANGE_KEYWORD_ADD: {
      sql_t query = SQL`update messages
                        set keywords = ltrim(keywords || ' ' ||
                                             ${change->keyword}::text),
                            modseq = ${modseq}
                        from ${&ranges}
                        where mailbox_id = ${at->id}::uuid
                          and uid = r.u
                          and not expunged
                          and not (${change->keyword}::text =
                                   any (string_to_array(keywords, ' ')))`;
      failed = run(tx, conn, &query);
      break;
    }

    case S3BOX_CHANGE_KEYWORD_REMOVE: {
      sql_t query = SQL`update messages
                        set keywords = array_to_string(
                              array_remove(string_to_array(keywords, ' '),
                                           ${change->keyword}::text), ' '),
                            modseq = ${modseq}
                        from ${&ranges}
                        where mailbox_id = ${at->id}::uuid
                          and uid = r.u
                          and not expunged
                          and ${change->keyword}::text =
                              any (string_to_array(keywords, ' '))`;
      failed = run(tx, conn, &query);
      break;
    }

    case S3BOX_CHANGE_EXPUNGE: {
      long now = (long)time(NULL);
      sql_t query = SQL`update messages
                        set expunged = true, modseq = ${modseq},
                            expunged_at = ${now}
                        from ${&ranges}
                        where mailbox_id = ${at->id}::uuid
                          and uid = r.u
                          and not expunged`;
      failed = run(tx, conn, &query);
      expunged = true;
      break;
    }
    }

    free(uids.text);

    if (failed < 0)
      return -1;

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

  if (at->purged != NULL) {
    PQclear(at->purged);
    at->purged = NULL;
  }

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
    if (purge.purged != NULL)
      PQclear(purge.purged);
    purge.purged = NULL;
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
  PGresult *result;

  if (at->rows != NULL) {
    PQclear(at->rows);
    at->rows = NULL;
  }

  result = ask(tx, conn, &box);

  if (result == NULL)
    return -1;

  at->gone = PQntuples(result) == 0;

  if (!at->gone)
    readMailbox(result, 0, at->mailbox);

  PQclear(result);

  if (at->gone)
    return 0;

  at->rows = ask(tx, conn, &rows);
  return at->rows != NULL ? 0 : -1;
}

int s3boxDbPull(const char *id, uint64_t since, s3boxDbMailbox_t *mailbox,
                PGresult **rows, s3boxDbError_t *error) {

  pull_t at = {.id = id, .since = (long)since, .mailbox = mailbox};

  *rows = NULL;

  if (inTask(pullBody, &at, error, "db pull") < 0) {
    if (at.rows != NULL)
      PQclear(at.rows);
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

  if (at->rows != NULL) {
    PQclear(at->rows);
    at->rows = NULL;
  }

  at->rows = ask(tx, conn, &query);
  return at->rows != NULL ? 0 : -1;
}

PGresult *s3boxDbDictGet(const char *owner, const char *key,
                         s3boxDbError_t *error) {

  dictRead_t at = {.owner = owner, .key = key};

  if (inTask(dictGetBody, &at, error, "db dict get") < 0) {
    if (at.rows != NULL)
      PQclear(at.rows);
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

  if (at->rows != NULL) {
    PQclear(at->rows);
    at->rows = NULL;
  }

  at->rows = ask(tx, conn, &query);
  return at->rows != NULL ? 0 : -1;
}

PGresult *s3boxDbDictIter(const char *owner, const char *prefix,
                          s3boxDbError_t *error) {

  dictRead_t at = {.owner = owner, .prefix = prefix};

  if (inTask(dictIterBody, &at, error, "db dict iterate") < 0) {
    if (at.rows != NULL)
      PQclear(at.rows);
    return NULL;
  }

  return at.rows;
}

typedef struct {
  const s3boxDbDictChange_t *changes;
  size_t count;
  bool notFound;
} dictApply_t;

static int dictApplyBody(tx_t *tx, PGconn *conn, void *raw) {

  dictApply_t *at = raw;

  at->notFound = false;

  for (size_t i = 0; i < at->count; ++i) {

    const s3boxDbDictChange_t *change = &at->changes[i];

    switch (change->kind) {

    case S3BOX_DICT_SET: {
      sql_t query = SQL`insert into dict (owner, key, value)
                        values (${change->owner}, ${change->key},
                                ${change->value})
                        on conflict (owner, key)
                        do update set value = excluded.value`;
      if (run(tx, conn, &query) < 0)
        return -1;
      break;
    }

    case S3BOX_DICT_UNSET: {
      sql_t query = SQL`delete from dict
                        where owner = ${change->owner}
                          and key = ${change->key}`;
      if (run(tx, conn, &query) < 0)
        return -1;
      break;
    }

    case S3BOX_DICT_INC: {
      long diff = (long)change->diff;
      sql_t query = SQL`update dict
                        set value = (value::int8 + ${diff})::text
                        where owner = ${change->owner}
                          and key = ${change->key}
                        returning 1`;
      PGresult *result = ask(tx, conn, &query);

      if (result == NULL)
        return -1;

      if (PQntuples(result) == 0)
        at->notFound = true;

      PQclear(result);
      break;
    }
    }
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

  if (at->rows != NULL) {
    PQclear(at->rows);
    at->rows = NULL;
  }

  if (at->name != NULL) {
    sql_t query = SQL`select name, content, version from acls
                      where user_name = ${at->user} and name = ${at->name}`;
    at->rows = ask(tx, conn, &query);
  } else {
    sql_t query = SQL`select name, content, version from acls
                      where user_name = ${at->user} order by name`;
    at->rows = ask(tx, conn, &query);
  }

  return at->rows != NULL ? 0 : -1;
}

PGresult *s3boxDbAcls(const char *user, const char *name,
                      s3boxDbError_t *error) {

  acl_t at = {.user = user, .name = name};

  if (inTask(aclGetBody, &at, error, "db acl") < 0) {
    if (at.rows != NULL)
      PQclear(at.rows);
    return NULL;
  }

  return at.rows;
}

static int aclPutBody(tx_t *tx, PGconn *conn, void *raw) {

  acl_t *at = raw;
  PGresult *result;

  if (at->version == 0) {
    sql_t query = SQL`insert into acls (user_name, name, content, version)
                      values (${at->user}, ${at->name}, ${at->content}, 1)
                      on conflict do nothing
                      returning 1`;
    result = ask(tx, conn, &query);
  } else {
    sql_t query = SQL`update acls
                      set content = ${at->content}, version = version + 1
                      where user_name = ${at->user} and name = ${at->name}
                        and version = ${at->version}
                      returning 1`;
    result = ask(tx, conn, &query);
  }

  if (result == NULL)
    return -1;

  at->applied = PQntuples(result) > 0;
  PQclear(result);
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
