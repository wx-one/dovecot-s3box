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
 */
#include <meta_pg.h>
#include <meta_s3.h>
#include <meta_tasks.h>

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

  /* what was done, and whether anything failed */
  long tombstones, mailboxes, blobs, objects, kept, renumbered, snapshots;
  int failed;
} janitor_t;

static const char *env(const char *name, const char *otherwise) {
  const char *value = getenv(name);
  return value != NULL && *value ? value : otherwise;
}

/* --------------------------------------------------------------- database */

/** One statement, again while CockroachDB asks for it (40001). */
static PGresult *ask(PGconn *conn, const sql_t *query, janitor_t *j) {

  for (int attempt = 0; attempt < 12; ++attempt) {

    PGresult *result = conn.ask(query);
    const char *state;

    if (result == NULL) {
      fprintf(stderr, "s3box-janitor: %s", PQerrorMessage(conn));
      j->failed = 1;
      return NULL;
    }

    if (!meta_pgFailed(result))
      return result;

    state = PQresultErrorField(result, PG_DIAG_SQLSTATE);

    if (state == NULL || strcmp(state, "40001") != 0) {
      fprintf(stderr, "s3box-janitor: %s", PQresultErrorMessage(result));
      PQclear(result);
      j->failed = 1;
      return NULL;
    }

    PQclear(result);
    meta_sleepMs(10L << (attempt < 6 ? attempt : 6));
  }

  fprintf(stderr, "s3box-janitor: gave up retrying a conflict\n");
  j->failed = 1;
  return NULL;
}

static long count(PGresult *result, int column) {
  return PQntuples(result) > 0 ? atol(PQgetvalue(result, 0, column)) : 0;
}

/** Tombstones past their time, a batch at a time, the mailboxes told. */
static void tombstones(PGconn *conn, janitor_t *j) {

  long cut = (long)time(NULL) - j->tombstoneDays * 86400;
  long batch = BATCH;

  if (j->dryRun) {
    sql_t query = SQL`select count(*) from messages
                      where expunged and expunged_at < ${cut}`;
    PGresult *result = ask(conn, &query, j);
    if (result != NULL) {
      j->tombstones = count(result, 0);
      PQclear(result);
    }
    return;
  }

  for (;;) {

    sql_t query = SQL`with gone as (
                        delete from messages
                        where (mailbox_id, uid) in
                              (select mailbox_id, uid from messages
                               where expunged and expunged_at < ${cut}
                               limit ${batch})
                        returning mailbox_id, modseq),
                      marked as (
                        update mailboxes m
                        set purged_modseq = greatest(m.purged_modseq, g.top)
                        from (select mailbox_id, max(modseq) as top
                              from gone group by mailbox_id) g
                        where m.id = g.mailbox_id
                        returning m.id)
                      select (select count(*) from gone),
                             (select count(*) from marked)`;
    PGresult *result = ask(conn, &query, j);
    long removed;

    if (result == NULL)
      return;

    removed = count(result, 0);
    j->tombstones += removed;
    j->mailboxes += count(result, 1);
    PQclear(result);

    if (removed < batch)
      return;
  }
}

/* ---------------------------------------------------------------- objects */

static int removeObject(s3_t *store, const char *key, janitor_t *j) {

  fetch_answer_t answer;

  if (j->dryRun)
    return 0;

  answer = store.remove(key);

  if (!answer.ok && answer.status != 404) {
    fprintf(stderr, "s3box-janitor: deleting %s: %d %s\n", key, answer.status,
            answer.failed ? answer.why : "");
    answer.release();
    j->failed = 1;
    return -1;
  }

  answer.release();
  return 0;
}

/** Blob rows nothing live points at, with their objects. */
static void blobs(PGconn *conn, s3_t *store, janitor_t *j) {

  long cut = (long)time(NULL) - j->graceHours * 3600;
  long batch = BATCH;
  char key[512];

  for (;;) {

    PGresult *result;
    int rows;

    if (j->dryRun) {
      sql_t query = SQL`select encode(guid, 'hex') from blobs b
                        where created_at < ${cut}
                          and not exists (select 1 from messages m
                                          where m.guid = b.guid
                                            and not m.expunged)`;
      result = ask(conn, &query, j);
    } else {
      sql_t query = SQL`delete from blobs
                        where guid in
                              (select b.guid from blobs b
                               where b.created_at < ${cut}
                                 and not exists (select 1 from messages m
                                                 where m.guid = b.guid
                                                   and not m.expunged)
                               limit ${batch})
                        returning encode(guid, 'hex')`;
      result = ask(conn, &query, j);
    }

    if (result == NULL)
      return;

    rows = PQntuples(result);

    for (int row = 0; row < rows; ++row) {
      snprintf(key, sizeof key, "%sm/%s", j->prefix, PQgetvalue(result, row, 0));
      if (removeObject(store, key, j) == 0)
        j->blobs++;
    }

    PQclear(result);

    if (j->dryRun || rows < batch)
      return;
  }
}

/** Of `count` guids, the objects whose blob row is missing go. */
static void settleObjects(PGconn *conn, s3_t *store, char **guids, int count,
                          janitor_t *j) {

  size_t room = (size_t)count * 33 + 1;
  char *list = malloc(room);
  size_t at = 0;
  PGresult *result;
  char key[512];

  if (list == NULL) {
    j->failed = 1;
    return;
  }

  list[0] = '\0';
  for (int i = 0; i < count; ++i)
    at += (size_t)snprintf(list + at, room - at, "%s%s", i > 0 ? "," : "",
                           guids[i]);

  sql_t query = SQL`select encode(guid, 'hex') from blobs
                    where guid in (select decode(x, 'hex')
                                   from unnest(string_to_array(
                                     ${(const char *)list}, ',')) as x)`;
  result = ask(conn, &query, j);
  free(list);

  if (result == NULL)
    return;

  for (int i = 0; i < count; ++i) {

    bool known = false;

    for (int row = 0; row < PQntuples(result) && !known; ++row)
      known = strcmp(PQgetvalue(result, row, 0), guids[i]) == 0;

    if (known) {
      j->kept++;
      continue;
    }

    snprintf(key, sizeof key, "%sm/%s", j->prefix, guids[i]);
    if (removeObject(store, key, j) == 0)
      j->objects++;
  }

  PQclear(result);
}

/** Every object under m/ older than the grace, against the blob rows. */
static void objects(PGconn *conn, s3_t *store, janitor_t *j) {

  long long cut = (long long)time(NULL) - j->graceHours * 3600;
  char prefix[512];
  char *after = NULL;
  char *guids[ASK];
  int held = 0;

  snprintf(prefix, sizeof prefix, "%sm/", j->prefix);

  for (;;) {

    s3_page_t page = store.list(prefix, NULL, after);

    free(after);
    after = NULL;

    if (!page.ok) {
      fprintf(stderr, "s3box-janitor: listing %s: %d %s\n", prefix,
              page.status, page.failed ? page.why : "");
      j->failed = 1;
      page.release();
      break;
    }

    for (size_t at = 0; at < page.count; ++at) {

      const char *guid = page.objects[at].key + strlen(prefix);

      /* only what s3box wrote, and only once its commit is surely over */
      if (strlen(guid) != 32 || strspn(guid, "0123456789abcdef") != 32 ||
          page.objects[at].modified == 0 || page.objects[at].modified > cut) {
        j->kept++;
        continue;
      }

      guids[held] = strdup(guid);
      if (guids[held] == NULL) {
        j->failed = 1;
        continue;
      }

      if (++held == ASK) {
        settleObjects(conn, store, guids, held, j);
        while (held > 0)
          free(guids[--held]);
      }
    }

    if (page.truncated && page.next != NULL)
      after = strdup(page.next);

    page.release();

    if (after == NULL)
      break;
  }

  if (held > 0)
    settleObjects(conn, store, guids, held, j);

  while (held > 0)
    free(guids[--held]);
}

/**
 * Index snapshots (i/<mailbox id>) of mailboxes that are no more. A
 * snapshot of one that is still there stays, however old: the host that
 * starts from it pulls what is missing.
 */
static void snapshots(PGconn *conn, s3_t *store, janitor_t *j) {

  char prefix[512];
  char *after = NULL;

  snprintf(prefix, sizeof prefix, "%si/", j->prefix);

  for (;;) {

    s3_page_t page = store.list(prefix, NULL, after);

    free(after);
    after = NULL;

    if (!page.ok) {
      fprintf(stderr, "s3box-janitor: listing %s: %d %s\n", prefix,
              page.status, page.failed ? page.why : "");
      j->failed = 1;
      page.release();
      break;
    }

    for (size_t at = 0; at < page.count; ++at) {

      const char *key = page.objects[at].key;
      const char *id = key + strlen(prefix);
      sql_t query = SQL`select count(*) from mailboxes
                        where id = ${id}::uuid`;
      PGresult *result;

      if (strlen(id) != 36 || strspn(id, "0123456789abcdef-") != 36) {
        j->kept++;
        continue;
      }

      if ((result = ask(conn, &query, j)) == NULL)
        continue;

      if (count(result, 0) == 0) {
        if (j->dryRun)
          j->snapshots++;
        else if (removeObject(store, key, j) == 0)
          j->snapshots++;
      }

      PQclear(result);
    }

    if (page.truncated && page.next != NULL)
      after = strdup(page.next);

    page.release();

    if (after == NULL)
      break;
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

/**
 * One mailbox made again with uids from 1, in one transaction: 1 done, 0
 * nothing to do (it changed meanwhile), -1 failed, -2 to be tried again.
 */
static int renumberOne(PGconn *conn, const char *id) {

  long now = (long)time(NULL);
  long step = S3BOX_MODSEQ_STEP;
  long at = (long)S3BOX_RENUMBER_AT;
  const char *state = "";
  PGresult *result;
  char fresh[40];
  int answer = -1;

  sql_t retire = SQL`update mailboxes
                     set name = name || e'\x01retired\x01' || id::text
                     where id = ${id}::uuid and next_uid > ${at}
                       and strpos(name, e'\x01') = 0
                     returning user_name,
                               substr(name, 1, strpos(name, e'\x01') - 1),
                               greatest(uid_validity + 1, ${now}),
                               highest_modseq + ${step}`;

  if (conn.query("BEGIN ISOLATION LEVEL SERIALIZABLE") == NULL)
    return -1;

  result = inTx(conn, &retire, &state);

  if (result == NULL)
    goto rollback;

  if (PQntuples(result) == 0) {
    PQclear(result);
    answer = 0;
    goto rollback;
  }

  {
    const char *user = PQgetvalue(result, 0, 0);
    const char *name = PQgetvalue(result, 0, 1);
    long validity = atol(PQgetvalue(result, 0, 2));
    long modseq = atol(PQgetvalue(result, 0, 3));
    sql_t make = SQL`insert into mailboxes (id, user_name, name, uid_validity,
                                            next_uid, highest_modseq,
                                            created_at)
                     values (gen_random_uuid(), ${user}, ${name},
                             ${validity}, 1, ${modseq}, ${now})
                     returning id::text`;
    PGresult *made = inTx(conn, &make, &state);

    PQclear(result);

    if (made == NULL)
      goto rollback;

    snprintf(fresh, sizeof fresh, "%s", PQgetvalue(made, 0, 0));
    PQclear(made);

    {
      const char *newId = fresh;
      long limit = RENUMBER_MAX_LIVE;
      sql_t copy = SQL`insert into messages (mailbox_id, uid, guid, flags,
                                             keywords, modseq, expunged,
                                             received_at, saved_at, size)
                       select ${newId}::uuid,
                              row_number() over (order by uid), guid, flags,
                              keywords, ${modseq}, false, received_at,
                              saved_at, size
                       from messages
                       where mailbox_id = ${id}::uuid and not expunged`;
      sql_t live = SQL`select count(*) from messages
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
      PGresult *counted = inTx(conn, &live, &state);
      long many;

      if (counted == NULL)
        goto rollback;

      many = atol(PQgetvalue(counted, 0, 0));
      PQclear(counted);

      if (many > limit) {
        fprintf(stderr,
                "s3box-janitor: mailbox %s has %ld messages, more than one "
                "renumbering takes (%ld): left as it is\n",
                id, many, limit);
        goto rollback;
      }

      if ((result = inTx(conn, &copy, &state)) == NULL)
        goto rollback;
      PQclear(result);
      if ((result = inTx(conn, &next, &state)) == NULL)
        goto rollback;
      PQclear(result);
      if ((result = inTx(conn, &attributes, &state)) == NULL)
        goto rollback;
      PQclear(result);
    }
  }

  result = conn.query("COMMIT");
  if (result == NULL || meta_pgFailed(result)) {
    const char *code =
        result != NULL ? PQresultErrorField(result, PG_DIAG_SQLSTATE) : NULL;
    if (result != NULL)
      PQclear(result);
    return code != NULL && strcmp(code, "40001") == 0 ? -2 : -1;
  }
  PQclear(result);
  return 1;

rollback:
  result = conn.query("ROLLBACK");
  if (result != NULL)
    PQclear(result);
  return strcmp(state, "40001") == 0 ? -2 : answer;
}

/** Mailboxes past S3BOX_RENUMBER_AT made again; retired ones removed. */
static void renumber(PGconn *conn, janitor_t *j) {

  long at = (long)S3BOX_RENUMBER_AT;
  long batch = BATCH;
  sql_t due = SQL`select id::text from mailboxes
                  where next_uid > ${at} and strpos(name, e'\x01') = 0`;
  sql_t retired = SQL`select id::text from mailboxes
                      where strpos(name, e'\x01retired\x01') > 0`;
  PGresult *rows = ask(conn, &due, j);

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

  PQclear(rows);

  if (j->dryRun)
    return;

  /* the old ones: their rows a batch at a time, then the row itself. Their
     blobs are the new mailbox's now, or were purged when expunged. */
  if ((rows = ask(conn, &retired, j)) == NULL)
    return;

  for (int row = 0; row < PQntuples(rows); ++row) {

    const char *id = PQgetvalue(rows, row, 0);
    sql_t drain = SQL`delete from messages
                      where mailbox_id = ${id}::uuid
                        and uid in (select uid from messages
                                    where mailbox_id = ${id}::uuid
                                    limit ${batch})`;
    sql_t drop = SQL`delete from mailboxes where id = ${id}::uuid`;
    PGresult *result;
    long removed;

    do {
      if ((result = ask(conn, &drain, j)) == NULL)
        break;
      removed = atol(PQcmdTuples(result));
      PQclear(result);
    } while (removed >= batch);

    if (result != NULL && (result = ask(conn, &drop, j)) != NULL)
      PQclear(result);
  }

  PQclear(rows);
}

static void *janitor(void *raw) {

  janitor_t *j = raw;
  PGconn *conn = meta_pgOpen(j->db);
  s3_t store;

  if (conn == NULL || PQstatus(conn) != CONNECTION_OK) {
    fprintf(stderr, "s3box-janitor: %s",
            conn != NULL ? PQerrorMessage(conn) : "out of memory\n");
    j->failed = 1;
    if (conn != NULL)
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
    j->failed = 1;
    if (isolation != NULL)
      PQclear(isolation);
    conn.close();
    return NULL;
  }
  PQclear(isolation);

  store = meta_s3(j->url, j->bucket)
              .region(j->region)
              .keys(j->accessKey, j->secretKey)
              .virtualHosted(j->virtualHost);

  renumber(conn, j);
  tombstones(conn, j);
  blobs(conn, &store, j);
  objects(conn, &store, j);
  snapshots(conn, &store, j);

  conn.close();
  return NULL;
}

static void usage(void) {
  fprintf(stderr, "usage: s3box-janitor [--dry-run] [--tombstone-days N] "
                  "[--grace-hours N]\n"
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
      {"help", no_argument, NULL, 'h'},
      {NULL, 0, NULL, 0},
  };
  janitor_t j;
  int option;
  task run;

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

  while ((option = getopt_long(argc, argv, "nt:g:h", options, NULL)) != -1) {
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
    default:
      usage();
      return option == 'h' ? 0 : 64;
    }
  }

  if (j.db == NULL || j.url == NULL || j.bucket == NULL ||
      j.accessKey == NULL || j.secretKey == NULL || j.tombstoneDays < 0 ||
      j.graceHours < 0) {
    usage();
    return 64;
  }

  go run janitor(&j);
  join run;

  printf("%stombstones %ld (in %ld mailboxes), blobs %ld, objects %ld, "
         "objects kept %ld, index snapshots %ld; %s %ld mailboxes\n",
         j.dryRun ? "would remove: " : "removed: ", j.tombstones,
         j.mailboxes, j.blobs, j.objects, j.kept, j.snapshots,
         j.dryRun ? "would renumber" : "renumbered", j.renumbered);

  return j.failed ? 1 : 0;
}
