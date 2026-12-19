/**
 * s3box-janitor: what s3box leaves behind on purpose or by accident, removed.
 *
 *   tombstones    an expunged message stays a row so that hosts that pull
 *                 later learn of it. Older than --tombstone-days they go,
 *                 and their mailbox remembers the newest modseq removed: an
 *                 index that pulled last before it compares itself whole.
 *   blobs         a blob row no message that is not expunged points at -
 *                 left when deleting its object failed - goes with its
 *                 object.
 *   renumbered    a mailbox past half of IMAP's 32-bit uids: made again
 *                 under a new id and uid_validity, its live messages with
 *                 uids from 1, metadata and all; the old one hidden (a \x01
 *                 in its name) and its rows removed a batch at a time. Every
 *                 host rebuilds its index, every client loads it again once.
 *   snapshots     an index snapshot under i/ whose mailbox is gone
 *   objects       an object under m/ with no blob row: uploaded by a save
 *                 whose commit never came. Older than --grace-hours it goes;
 *                 younger, its commit may still be on the way.
 *
 * Run it from cron on one host; two at once do no harm, only twice the work.
 *
 *   S3BOX_DB         libpq conninfo
 *   S3BOX_S3_URL     endpoint, without the bucket
 *   S3BOX_S3_BUCKET  S3BOX_S3_REGION  S3BOX_S3_ACCESS_KEY  S3BOX_S3_SECRET_KEY
 *   S3BOX_S3_PREFIX  what fs_s3_prefix is in the s3box { } filter
 *   S3BOX_S3_VIRTUAL_HOST=yes   bucket.host/key
 *
 *   s3box-janitor [--dry-run] [--tombstone-days N] [--grace-hours N]
 *                 [--workers N]
 *
 * Tombstones are removed by --workers tasks, each on a connection of its
 * own: one mailbox per transaction is a round trip each, and one after the
 * other they did not keep up with a server expunging all day.
 */
#include <meta_pg.h>
#include <meta_s3.h>
#include <meta_tasks.h>
#include <meta_text.h>

#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "s3box-db.h"

/* rows a statement removes at once, so no transaction grows without end */
#define BATCH 2000
/* objects asked about at once */
#define ASK 500

typedef struct {
  const char *db;
  const char *url, *bucket, *region, *accessKey, *secretKey, *prefix;
  int virtualHost;
  long tombstoneDays, graceHours;
  int dryRun;
  int workers;

  /* what was done, and whether anything failed */
  long tombstones, mailboxes, blobs, objects, kept, renumbered, snapshots;
  int failed;
} janitor_t;

static const char *env(const char *name, const char *otherwise) {
  const char *value = getenv(name);
  return value != NULL && *value ? value : otherwise;
}

/* --------------------------------------------------------------- database */

/** One statement, again while CockroachDB asks for it (40001). NULL, said
    on stderr and in `failed`, when it did not work. */
static PGresult *ask(PGconn *conn, const sql_t *query, int *failed) {

  for (int attempt = 0; attempt < 12; ++attempt) {

    PGresult *result = conn.ask(query);

    if (result == NULL) {
      fprintf(stderr, "s3box-janitor: %s", PQerrorMessage(conn));
      *failed = 1;
      return NULL;
    }

    if (!meta_pgFailed(result))
      return result;

    const char *state = PQresultErrorField(result, PG_DIAG_SQLSTATE);

    if (state == NULL || strcmp(state, "40001") != 0) {
      fprintf(stderr, "s3box-janitor: %s", PQresultErrorMessage(result));
      PQclear(result);
      *failed = 1;
      return NULL;
    }

    PQclear(result);
    meta_sleepMs(10L << (attempt < 6 ? attempt : 6));
  }

  fprintf(stderr, "s3box-janitor: gave up retrying a conflict\n");
  *failed = 1;
  return NULL;
}

static long count(PGresult *result, int column) {
  return PQntuples(result) > 0 ? atol(PQgetvalue(result, 0, column)) : 0;
}

/** A connection, serializable outside a transaction too; NULL, said. */
static PGconn *openDb(const char *db) {

  PGconn *conn = meta_pgOpen(db);

  if (conn == NULL || PQstatus(conn) != CONNECTION_OK) {
    fprintf(stderr, "s3box-janitor: %s",
            conn != NULL ? PQerrorMessage(conn) : "out of memory\n");
    conn.close();
    return NULL;
  }

  /* what the janitor runs outside a transaction must be as serializable
     as the rest: the default on CockroachDB, not on PostgreSQL */
  PGresult *isolation =
      conn.query("SET default_transaction_isolation = 'serializable'");

  if (isolation == NULL || meta_pgFailed(isolation)) {
    fprintf(stderr, "s3box-janitor: %s",
            isolation != NULL ? PQresultErrorMessage(isolation)
                              : PQerrorMessage(conn));
    conn.close();
    return NULL;
  }

  return conn;
}

/* ------------------------------------------------------------ tombstones */

/** One mailbox's tombstones of a batch: its id, and the uids as an array
    the database reads, `{1,2,3}`. Whoever receives one owns it. */
typedef struct {
  char id[40];
  char[] uids;
} grave_t;

typedef @chan(grave_t *, 64) graves_t;

/** One worker: its connection, and what it did. */
typedef struct {
  PGconn *conn;
  graves_t *graves;
  long tombstones, mailboxes;
  int failed;
} digger_t;

/** One mailbox's tombstones: the rows and the mailbox's purged_modseq in
    one transaction that touches that mailbox alone. */
static void bury(digger_t *d, const grave_t *grave) {

  const char *id = grave->id;
  const char *uids = grave->uids.items;
  sql_t query = SQL`with gone as (
                      delete from messages
                      where mailbox_id = ${id}::uuid
                        and uid = any(${uids}::int8[])
                        and expunged
                      returning modseq),
                    marked as (
                      update mailboxes
                      set purged_modseq = greatest(purged_modseq,
                                                   (select max(modseq)
                                                    from gone))
                      where id = ${id}::uuid
                        and exists (select 1 from gone)
                      returning id)
                    select (select count(*) from gone),
                           (select count(*) from marked)`;

  defer query.release();

  PGresult *result = ask(d->conn, &query, &d->failed);

  if (result == NULL)
    return;

  d->tombstones += count(result, 0);
  d->mailboxes += count(result, 1);
}

/** A worker's task: graves until there are none. After a failure the rest
    are only taken off the channel, so the one filling it is not left
    waiting. */
static void dig(digger_t *d) {

  grave_t *grave;

  while (d->graves->receive(&grave)) {

    if (!d->failed)
      bury(d, grave);

    grave->uids.release();
    free(grave);
  }
}

/** The graves of one batch - rows sorted by mailbox - into the channel.
    false when there was no memory for one. */
static bool fill(graves_t *graves, const PGresult *rows) {

  int count = PQntuples(rows);

  for (int from = 0; from < count;) {

    const char *id = PQgetvalue(rows, from, 0);
    grave_t *grave = calloc(1, sizeof *grave);
    bool fits = grave != NULL;
    int to = from;

    if (fits) {
      text_t named = TEXT`${id}`;
      named.into(grave->id, sizeof grave->id);
      fits = grave->uids.push('{');
    }

    for (; fits && to < count && strcmp(PQgetvalue(rows, to, 0), id) == 0;
         ++to) {
      if (to > from)
        fits = grave->uids.push(',');
      for (const char *at = PQgetvalue(rows, to, 1); fits && *at; ++at)
        fits = grave->uids.push(*at);
    }

    fits = fits && grave->uids.push('}') && grave->uids.push('\0');

    if (!fits) {
      if (grave != NULL) {
        grave->uids.release();
        free(grave);
      }
      return false;
    }

    graves->send(grave);
    from = to;
  }

  return true;
}

typedef PGconn *[] pool_t;

/**
 * Tombstones past their time: found a batch at a time, removed one mailbox
 * at a time, by every connection in the pool at once. One statement for the
 * whole batch held the rows of hundreds of mailboxes - the rows every save
 * and every flag change writes - and under load it conflicted with all of
 * them and never got through.
 *
 * A batch is done before the next is looked for: the rows still being
 * removed would be found again.
 */
static void tombstones(PGconn *conn, pool_t *pool, janitor_t *j) {

  long cut = (long)time(NULL) - j->tombstoneDays * 86400;
  long batch = BATCH;

  if (j->dryRun) {
    sql_t query = SQL`select count(*) from messages
                      where expunged and expunged_at < ${cut}`;
    defer query.release();
    PGresult *result = ask(conn, &query, &j->failed);
    if (result != NULL)
      j->tombstones = count(result, 0);
    return;
  }

  sql_t find = SQL`select mailbox_id::text, uid
                   from (select mailbox_id, uid from messages
                         where expunged and expunged_at < ${cut}
                         limit ${batch}) t
                   order by mailbox_id, uid`;

  defer find.release();

  for (;;) {

    PGresult *rows = ask(conn, &find, &j->failed);

    if (rows == NULL)
      return;

    digger_t diggers[pool->count];
    graves_t graves;
    bool filled;

    task {
      for (size_t w = 0; w < pool->count; ++w) {
        diggers[w] = (digger_t){.conn = (*pool)[w], .graves = &graves};
        go dig(&diggers[w]);
      }

      filled = fill(&graves, rows);
      graves.close();
    }

    for (size_t w = 0; w < pool->count; ++w) {
      j->tombstones += diggers[w].tombstones;
      j->mailboxes += diggers[w].mailboxes;
      j->failed |= diggers[w].failed;
    }

    if (!filled) {
      fprintf(stderr, "s3box-janitor: out of memory\n");
      j->failed = 1;
    }

    if (j->failed || PQntuples(rows) < batch)
      return;
  }
}

/* ---------------------------------------------------------------- objects */

static int removeObject(s3_t *store, const char *key, janitor_t *j) {

  if (j->dryRun)
    return 0;

  fetch_answer_t answer = store.remove(key);

  defer answer.release();

  if (!answer.ok && answer.status != 404) {
    fprintf(stderr, "s3box-janitor: deleting %s: %d %s\n", key, answer.status,
            answer.failed ? answer.why : "");
    j->failed = 1;
    return -1;
  }

  return 0;
}

/** The object of a blob. */
static int removeBlob(s3_t *store, const char *guid, janitor_t *j) {

  char key[512];
  text_t named = TEXT`${j->prefix}m/${guid}`;

  named.into(key, sizeof key);
  return removeObject(store, key, j);
}

/** Blob rows nothing live points at, with their objects. */
static void blobs(PGconn *conn, s3_t *store, janitor_t *j) {

  long cut = (long)time(NULL) - j->graceHours * 3600;
  long batch = BATCH;
  sql_t query = j->dryRun
                    ? SQL`select encode(guid, 'hex') from blobs b
                          where created_at < ${cut}
                            and not exists (select 1 from messages m
                                            where m.guid = b.guid
                                              and not m.expunged)`
                    : SQL`delete from blobs
                          where guid in
                                (select b.guid from blobs b
                                 where b.created_at < ${cut}
                                   and not exists (select 1 from messages m
                                                   where m.guid = b.guid
                                                     and not m.expunged)
                                 limit ${batch})
                          returning encode(guid, 'hex')`;

  defer query.release();

  for (;;) {

    PGresult *result = ask(conn, &query, &j->failed);

    if (result == NULL)
      return;

    int rows = PQntuples(result);

    for (int row = 0; row < rows; ++row)
      if (removeBlob(store, PQgetvalue(result, row, 0), j) == 0)
        j->blobs++;

    if (j->dryRun || rows < batch)
      return;
  }
}

/** An object's guid, as the database encodes it. */
typedef struct {
  char hex[33];
} guid_t;

typedef guid_t[] guids_t;

/** Of the guids held, the objects whose blob row is missing go. */
static void settleObjects(PGconn *conn, s3_t *store, const guids_t *guids,
                          janitor_t *j) {

  char[] list;

  defer list.release();

  for (size_t i = 0; i < guids->count; ++i) {
    if (i > 0 && !list.push(','))
      break;
    for (const char *at = (*guids)[i].hex; *at; ++at)
      if (!list.push(*at))
        break;
  }

  if (!list.push('\0')) {
    fprintf(stderr, "s3box-janitor: out of memory\n");
    j->failed = 1;
    return;
  }

  const char *text = list.items;
  sql_t query = SQL`select encode(guid, 'hex') from blobs
                    where guid in (select decode(x, 'hex')
                                   from unnest(string_to_array(
                                     ${text}, ',')) as x)`;

  defer query.release();

  PGresult *result = ask(conn, &query, &j->failed);

  if (result == NULL)
    return;

  for (size_t i = 0; i < guids->count; ++i) {

    const char *guid = (*guids)[i].hex;
    bool known = false;

    for (int row = 0; row < PQntuples(result) && !known; ++row)
      known = strcmp(PQgetvalue(result, row, 0), guid) == 0;

    if (known)
      j->kept++;
    else if (removeBlob(store, guid, j) == 0)
      j->objects++;
  }
}

/** Every object under m/ older than the grace, against the blob rows. */
static void objects(PGconn *conn, s3_t *store, janitor_t *j) {

  long long cut = (long long)time(NULL) - j->graceHours * 3600;
  char prefix[512];
  char after[1024] = "";
  guids_t held;
  text_t under = TEXT`${j->prefix}m/`;

  under.into(prefix, sizeof prefix);

  for (;;) {

    s3_page_t page = store.list(prefix, NULL, after[0] ? after : NULL);

    defer page.release();

    if (!page.ok) {
      fprintf(stderr, "s3box-janitor: listing %s: %d %s\n", prefix,
              page.status, page.failed ? page.why : "");
      j->failed = 1;
      break;
    }

    for (size_t at = 0; at < page.count; ++at) {

      const char *guid = page.objects[at].key + strlen(prefix);
      guid_t one;

      /* only what s3box wrote, and only once its commit is surely over */
      if (strlen(guid) != 32 || strspn(guid, "0123456789abcdef") != 32 ||
          page.objects[at].modified == 0 || page.objects[at].modified > cut) {
        j->kept++;
        continue;
      }

      memcpy(one.hex, guid, sizeof one.hex);

      if (!held.push(one)) {
        j->failed = 1;
        continue;
      }

      if (held.count == ASK) {
        settleObjects(conn, store, &held, j);
        held.count = 0;
      }
    }

    if (!page.truncated || page.next == NULL)
      break;

    text_t next = TEXT`${page.next}`;
    next.into(after, sizeof after);
  }

  if (held.count > 0)
    settleObjects(conn, store, &held, j);
}

/**
 * Index snapshots (i/<mailbox id>) of mailboxes that are no more. A
 * snapshot of one that is still there stays, however old: the host that
 * starts from it pulls what is missing.
 */
static void snapshots(PGconn *conn, s3_t *store, janitor_t *j) {

  char prefix[512];
  char after[1024] = "";
  text_t under = TEXT`${j->prefix}i/`;

  under.into(prefix, sizeof prefix);

  for (;;) {

    s3_page_t page = store.list(prefix, NULL, after[0] ? after : NULL);

    defer page.release();

    if (!page.ok) {
      fprintf(stderr, "s3box-janitor: listing %s: %d %s\n", prefix,
              page.status, page.failed ? page.why : "");
      j->failed = 1;
      break;
    }

    for (size_t at = 0; at < page.count; ++at) {

      const char *key = page.objects[at].key;
      const char *id = key + strlen(prefix);

      if (strlen(id) != 36 || strspn(id, "0123456789abcdef-") != 36) {
        j->kept++;
        continue;
      }

      sql_t query = SQL`select count(*) from mailboxes
                        where id = ${id}::uuid`;

      defer query.release();

      PGresult *result = ask(conn, &query, &j->failed);

      if (result == NULL || count(result, 0) > 0)
        continue;

      if (j->dryRun || removeObject(store, key, j) == 0)
        j->snapshots++;
    }

    if (!page.truncated || page.next == NULL)
      break;

    text_t next = TEXT`${page.next}`;
    next.into(after, sizeof after);
  }
}

/* ------------------------------------------------------------- uids */

/* one transaction copies them all: past this many it is left, and said */
#define RENUMBER_MAX_LIVE 100000L

/** A statement inside an open transaction: no retries of its own. */
static PGresult *inTx(PGconn *conn, const sql_t *query, const char **state) {

  PGresult *result = conn.ask(query);

  if (result == NULL) {
    *state = "";
    return NULL;
  }

  if (meta_pgFailed(result)) {
    const char *code = PQresultErrorField(result, PG_DIAG_SQLSTATE);
    *state = code != NULL && strcmp(code, "40001") == 0 ? "40001" : "";
    fprintf(stderr, "s3box-janitor: %s", PQresultErrorMessage(result));
    PQclear(result);
    return NULL;
  }

  return result;
}

/** The statements of one renumbering, in a transaction already open: 1
    done, 0 nothing to do (it changed meanwhile), -1 failed. */
static int renumberIn(PGconn *conn, const char *id, const char **state) {

  long now = (long)time(NULL);
  long step = S3BOX_MODSEQ_STEP;
  long at = (long)S3BOX_RENUMBER_AT;
  long limit = RENUMBER_MAX_LIVE;
  sql_t retire = SQL`update mailboxes
                     set name = name || e'\x01retired\x01' || id::text
                     where id = ${id}::uuid and next_uid > ${at}
                       and strpos(name, e'\x01') = 0
                     returning user_name,
                               substr(name, 1, strpos(name, e'\x01') - 1),
                               greatest(uid_validity + 1, ${now}),
                               highest_modseq + ${step}`;

  defer retire.release();

  PGresult *retired = inTx(conn, &retire, state);

  if (retired == NULL)
    return -1;

  if (PQntuples(retired) == 0)
    return 0;

  const char *user = PQgetvalue(retired, 0, 0);
  const char *name = PQgetvalue(retired, 0, 1);
  long validity = atol(PQgetvalue(retired, 0, 2));
  long modseq = atol(PQgetvalue(retired, 0, 3));
  sql_t make = SQL`insert into mailboxes (id, user_name, name, uid_validity,
                                          next_uid, highest_modseq,
                                          created_at)
                   values (gen_random_uuid(), ${user}, ${name},
                           ${validity}, 1, ${modseq}, ${now})
                   returning id::text`;

  defer make.release();

  PGresult *made = inTx(conn, &make, state);

  if (made == NULL)
    return -1;

  const char *newId = PQgetvalue(made, 0, 0);
  sql_t live = SQL`select count(*) from messages
                   where mailbox_id = ${id}::uuid and not expunged`;
  sql_t copy = SQL`insert into messages (mailbox_id, uid, guid, flags,
                                         keywords, modseq, expunged,
                                         received_at, saved_at, size)
                   select ${newId}::uuid,
                          row_number() over (order by uid), guid, flags,
                          keywords, ${modseq}, false, received_at,
                          saved_at, size
                   from messages
                   where mailbox_id = ${id}::uuid and not expunged`;
  sql_t next = SQL`update mailboxes
                   set next_uid = (select coalesce(max(uid), 0) + 1
                                   from messages
                                   where mailbox_id = ${newId}::uuid)
                   where id = ${newId}::uuid`;
  /* METADATA is under the mailbox's guid, which is its id */
  sql_t attributes = SQL`
      update dict
      set key = replace(key,
                        '/' || replace(${id}::text, '-', '') || '/',
                        '/' || replace(${newId}::text, '-', '') || '/')
      where key like 'priv/' || replace(${id}::text, '-', '') || '/%'
         or key like 'shared/' || replace(${id}::text, '-', '') || '/%'`;

  defer live.release();
  defer copy.release();
  defer next.release();
  defer attributes.release();

  PGresult *counted = inTx(conn, &live, state);

  if (counted == NULL)
    return -1;

  long many = atol(PQgetvalue(counted, 0, 0));

  if (many > limit) {
    fprintf(stderr,
            "s3box-janitor: mailbox %s has %ld messages, more than one "
            "renumbering takes (%ld): left as it is\n",
            id, many, limit);
    return -1;
  }

  PGresult *copied = inTx(conn, &copy, state);

  if (copied == NULL)
    return -1;

  PGresult *numbered = inTx(conn, &next, state);

  if (numbered == NULL)
    return -1;

  PGresult *moved = inTx(conn, &attributes, state);

  return moved != NULL ? 1 : -1;
}

/** Whether a result is there and not a failure; its SQLSTATE if it is. */
static bool worked(const PGresult *result, const char **state) {

  if (result != NULL && !meta_pgFailed(result))
    return true;

  const char *code =
      result != NULL ? PQresultErrorField(result, PG_DIAG_SQLSTATE) : NULL;

  *state = code != NULL && strcmp(code, "40001") == 0 ? "40001" : "";
  return false;
}

/**
 * One mailbox made again with uids from 1, in one transaction: 1 done, 0
 * nothing to do (it changed meanwhile), -1 failed, -2 to be tried again.
 */
static int renumberOne(PGconn *conn, const char *id) {

  const char *state = "";
  PGresult *begun = conn.query("BEGIN ISOLATION LEVEL SERIALIZABLE");

  if (!worked(begun, &state))
    return -1;

  int answer = renumberIn(conn, id, &state);

  if (answer > 0) {
    PGresult *committed = conn.query("COMMIT");
    if (worked(committed, &state))
      return 1;
    return strcmp(state, "40001") == 0 ? -2 : -1;
  }

  PQclear(conn.query("ROLLBACK"));
  return strcmp(state, "40001") == 0 ? -2 : answer;
}

/** The rows of a retired mailbox, a batch at a time, then the row itself.
    Its blobs are the new mailbox's now, or were purged when expunged. */
static void removeRetired(PGconn *conn, const char *id, janitor_t *j) {

  long batch = BATCH;
  sql_t drain = SQL`delete from messages
                    where mailbox_id = ${id}::uuid
                      and uid in (select uid from messages
                                  where mailbox_id = ${id}::uuid
                                  limit ${batch})`;
  sql_t drop = SQL`delete from mailboxes where id = ${id}::uuid`;

  defer drain.release();
  defer drop.release();

  long removed;

  do {
    PGresult *drained = ask(conn, &drain, &j->failed);

    if (drained == NULL)
      return;

    /* by hand: meta leaves a result in a do-while body alone */
    removed = atol(PQcmdTuples(drained));
    PQclear(drained);
  } while (removed >= batch);

  PQclear(ask(conn, &drop, &j->failed));
}

/** Mailboxes past S3BOX_RENUMBER_AT made again; retired ones removed. */
static void renumber(PGconn *conn, janitor_t *j) {

  long at = (long)S3BOX_RENUMBER_AT;
  sql_t due = SQL`select id::text from mailboxes
                  where next_uid > ${at} and strpos(name, e'\x01') = 0`;
  sql_t retired = SQL`select id::text from mailboxes
                      where strpos(name, e'\x01retired\x01') > 0`;

  defer due.release();
  defer retired.release();

  PGresult *rows = ask(conn, &due, &j->failed);

  if (rows == NULL)
    return;

  for (int row = 0; row < PQntuples(rows); ++row) {

    const char *id = PQgetvalue(rows, row, 0);
    int done = -2;

    if (j->dryRun) {
      j->renumbered++;
      continue;
    }

    for (int attempt = 0; attempt < 12 && done == -2; ++attempt) {
      done = renumberOne(conn, id);
      if (done == -2)
        meta_sleepMs(10L << (attempt < 6 ? attempt : 6));
    }

    if (done > 0)
      j->renumbered++;
    else if (done < 0)
      j->failed = 1;
  }

  if (j->dryRun)
    return;

  PGresult *old = ask(conn, &retired, &j->failed);

  if (old == NULL)
    return;

  for (int row = 0; row < PQntuples(old); ++row)
    removeRetired(conn, PQgetvalue(old, row, 0), j);
}

static void janitor(janitor_t *j) {

  PGconn *conn = openDb(j->db);
  pool_t pool;

  if (conn == NULL) {
    j->failed = 1;
    return;
  }

  /* the workers' connections; as many as open, at least the one there is */
  for (int w = 0; w < j->workers; ++w) {
    PGconn *more = openDb(j->db);
    if (more == NULL || !pool.push(more)) {
      more.close();
      break;
    }
  }

  if (pool.count == 0)
    pool.push(conn);

  s3_t store = meta_s3(j->url, j->bucket)
                   .region(j->region)
                   .keys(j->accessKey, j->secretKey)
                   .virtualHosted(j->virtualHost);

  renumber(conn, j);
  tombstones(conn, &pool, j);
  blobs(conn, &store, j);
  objects(conn, &store, j);
  snapshots(conn, &store, j);

  for (size_t w = 0; w < pool.count; ++w)
    if (pool[w] != conn)
      pool[w].close();

  pool.release();
  conn.close();
}

static void usage(void) {
  fprintf(stderr, "usage: s3box-janitor [--dry-run] [--tombstone-days N] "
                  "[--grace-hours N] [--workers N]\n"
                  "  S3BOX_DB, S3BOX_S3_URL, S3BOX_S3_BUCKET, "
                  "S3BOX_S3_ACCESS_KEY, S3BOX_S3_SECRET_KEY\n"
                  "  and optionally S3BOX_S3_REGION, S3BOX_S3_PREFIX, "
                  "S3BOX_S3_VIRTUAL_HOST\n");
}

int main(int argc, char **argv) {

  static const struct option options[] = {
      {"dry-run", no_argument, NULL, 'n'},
      {"tombstone-days", required_argument, NULL, 't'},
      {"grace-hours", required_argument, NULL, 'g'},
      {"workers", required_argument, NULL, 'w'},
      {"help", no_argument, NULL, 'h'},
      {NULL, 0, NULL, 0},
  };
  janitor_t j;
  int option;

  memset(&j, 0, sizeof j);
  j.db = env("S3BOX_DB", NULL);
  j.url = env("S3BOX_S3_URL", NULL);
  j.bucket = env("S3BOX_S3_BUCKET", NULL);
  j.region = env("S3BOX_S3_REGION", "us-east-1");
  j.accessKey = env("S3BOX_S3_ACCESS_KEY", NULL);
  j.secretKey = env("S3BOX_S3_SECRET_KEY", NULL);
  j.prefix = env("S3BOX_S3_PREFIX", "");
  j.virtualHost = strcmp(env("S3BOX_S3_VIRTUAL_HOST", "no"), "yes") == 0;
  j.tombstoneDays = 30;
  j.graceHours = 24;
  j.workers = 8;

  while ((option = getopt_long(argc, argv, "nt:g:w:h", options, NULL)) != -1) {
    switch (option) {
    case 'n':
      j.dryRun = 1;
      break;
    case 't':
      j.tombstoneDays = atol(optarg);
      break;
    case 'g':
      j.graceHours = atol(optarg);
      break;
    case 'w':
      j.workers = atoi(optarg);
      break;
    default:
      usage();
      return option == 'h' ? 0 : 64;
    }
  }

  if (j.db == NULL || j.url == NULL || j.bucket == NULL ||
      j.accessKey == NULL || j.secretKey == NULL || j.tombstoneDays < 0 ||
      j.graceHours < 0 || j.workers < 1 || j.workers > 64) {
    usage();
    return 64;
  }

  task {
    go janitor(&j);
  }

  printf("%stombstones %ld (in %ld mailboxes), blobs %ld, objects %ld, "
         "objects kept %ld, index snapshots %ld; %s %ld mailboxes\n",
         j.dryRun ? "would remove: " : "removed: ", j.tombstones,
         j.mailboxes, j.blobs, j.objects, j.kept, j.snapshots,
         j.dryRun ? "would renumber" : "renumbered", j.renumbered);

  return j.failed ? 1 : 0;
}
