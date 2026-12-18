/**
 * s3box-notify: IDLE on this host hears at once of a change on any host.
 *
 * One per host, beside Dovecot. An idling session makes a file named after
 * its mailbox in --dir and watches it with inotify (s3box_notify_dir); this
 * empties the file when the mailbox changed, wherever it changed:
 *
 *   here    a mail process that changed a mailbox says so in a datagram on
 *           <dir>/.socket. The file here is touched, and the word goes on,
 *           over UDP, to every peer (--peers).
 *   there   a datagram from a peer: the file here is touched. Nothing
 *           received is sent on - one hop, no loops.
 *   lost    datagrams are not waited for or acknowledged: one can be lost.
 *           So every --poll-seconds this asks the database, in one
 *           statement, for the mailboxes there are files of, and touches
 *           those whose highest_modseq moved since. And a session asks for
 *           itself every 60 seconds besides, should this not run at all.
 *
 *   S3BOX_DB   libpq conninfo, for the polling (without it: none)
 *
 *   s3box-notify [--dir /run/s3box-notify] [--port 24250]
 *                [--peers name[:port],...] [--secret-file FILE]
 *                [--poll-seconds 10] [--max-age-days 7]
 *
 * --peers are names resolved every 30 seconds, every address of each a
 * peer: in Kubernetes a headless Service, whose name gives every pod.
 * Itself among them does no harm (a file touched twice). With
 * --secret-file every datagram between hosts carries an HMAC-SHA256 of it
 * and one without the right one is dropped; without, a forged one can only
 * make a session sync for nothing.
 *
 * Run it as the user Dovecot's mail processes run as (mail_uid): they make
 * the files, and it has to be able to write to them.
 */
#include <meta_pg.h>
#include <meta_tasks.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <netdb.h>
#include <netinet/in.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define SOCKET_NAME ".socket"
#define RESOLVE_MS 30000L
#define SWEEP_MS (6L * 3600 * 1000)
/* mailbox ids per polling statement */
#define POLL_CHUNK 1000
/* datagrams taken in one go before the timers get a look */
#define DRAIN 256
#define MAX_PEERS 256

typedef char boxid_t[37];

typedef struct {
  boxid_t id;
  long long modseq; /* -1: the mailbox is gone */
} seen_t;

typedef struct {
  const char *db;
  const char *dir;
  const char *peers;
  int port;
  long pollMs;
  long maxAgeDays;
  unsigned char secret[256];
  size_t secretLength;

  int local, udp, family, events;
  struct sockaddr_storage peer[MAX_PEERS];
  socklen_t peerLength[MAX_PEERS];
  int peerCount;

  PGconn *conn;
  seen_t *seen;
  size_t seenCount;

  long received, sent, touched, polls;
} notify_t;

/* ------------------------------------------------------------------ ids */

/** A mailbox id as the database writes it, and nothing a path could abuse. */
static int isId(const char *text, size_t length) {

  if (length != 36)
    return 0;

  for (size_t i = 0; i < length; ++i) {
    char c = text[i];
    int dash = i == 8 || i == 13 || i == 18 || i == 23;
    if (dash ? c != '-'
             : !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return 0;
  }

  return 1;
}

static int byId(const void *a, const void *b) {
  return strcmp((const char *)a, (const char *)b);
}

/* ---------------------------------------------------------------- files */

typedef struct {
  const notify_t *n;
  boxid_t *ids;
  size_t count;
  long touched;
} touch_t;

/** One file emptied: a change inotify reports (IN_MODIFY) and stat sees. */
static int touchOne(const char *dir, const char *name) {

  char path[4096];
  int fd;

  if (snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path)
    return 0;

  /* only one that is there: a session waits on it */
  fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC | O_NOFOLLOW);

  if (fd < 0)
    return 0;

  close(fd);
  return 1;
}

static void touchWork(void *raw) {

  touch_t *t = raw;

  for (size_t i = 0; i < t->count; ++i)
    t->touched += touchOne(t->n->dir, t->ids[i]);
}

static void touchIds(notify_t *n, boxid_t *ids, size_t count) {

  touch_t t = {.n = n, .ids = ids, .count = count};

  if (count == 0)
    return;

  meta_offload(touchWork, &t);
  n->touched += t.touched;
}

typedef struct {
  const notify_t *n;
  int sweep;
  boxid_t *ids;
  size_t count, capacity;
  int failed;
} listing_t;

/** The mailboxes there are files of; the old files gone when sweeping. */
static void listWork(void *raw) {

  listing_t *l = raw;
  time_t oldest = time(NULL) - l->n->maxAgeDays * 86400;
  DIR *dir = opendir(l->n->dir);
  struct dirent *entry;

  if (dir == NULL) {
    l->failed = 1;
    return;
  }

  while ((entry = readdir(dir)) != NULL) {

    char path[4096];
    struct stat st;

    if (!isId(entry->d_name, strlen(entry->d_name)))
      continue;

    if (l->sweep &&
        snprintf(path, sizeof path, "%s/%s", l->n->dir, entry->d_name) <
            (int)sizeof path &&
        lstat(path, &st) == 0 && S_ISREG(st.st_mode) &&
        st.st_mtime < oldest) {
      unlink(path);
      continue;
    }

    if (l->count == l->capacity) {
      size_t more = l->capacity ? l->capacity * 2 : 64;
      boxid_t *grown = realloc(l->ids, more * sizeof *grown);
      if (grown == NULL) {
        l->failed = 1;
        break;
      }
      l->ids = grown;
      l->capacity = more;
    }

    memcpy(l->ids[l->count++], entry->d_name, 37);
  }

  closedir(dir);
}

/* ------------------------------------------------------------ datagrams */

/** "S3N1 <id>", with " <hmac>" when there is a secret: its length, or 0. */
static size_t packetOf(const notify_t *n, const char *id, char *out,
                       size_t size) {

  int length = snprintf(out, size, "S3N1 %s", id);

  if (length < 0 || (size_t)length >= size)
    return 0;

  if (n->secretLength > 0) {

    unsigned char mac[EVP_MAX_MD_SIZE];
    unsigned int macLength = 0;

    if (HMAC(EVP_sha256(), n->secret, (int)n->secretLength,
             (const unsigned char *)out, (size_t)length, mac,
             &macLength) == NULL ||
        (size_t)length + 1 + macLength * 2 >= size)
      return 0;

    out[length++] = ' ';
    for (unsigned int i = 0; i < macLength; ++i)
      length += snprintf(out + length, size - length, "%02x", mac[i]);
  }

  return (size_t)length;
}

/** The id a datagram is about, checked: 1, or 0 to drop it. */
static int idOfPacket(const notify_t *n, const char *packet, size_t length,
                      int fromPeer, boxid_t id) {

  char expected[160];
  size_t want;

  if (length < 5 + 36 || memcmp(packet, "S3N1 ", 5) != 0 ||
      !isId(packet + 5, 36))
    return 0;

  memcpy(id, packet + 5, 36);
  id[36] = '\0';

  /* from a mail process here: the socket's permissions are its check */
  if (!fromPeer || n->secretLength == 0)
    return length == 5 + 36 || fromPeer;

  want = packetOf(n, id, expected, sizeof expected);
  return want > 0 && want == length &&
         CRYPTO_memcmp(expected, packet, length) == 0;
}

static void forward(notify_t *n, const char *id) {

  char packet[160];
  size_t length = packetOf(n, id, packet, sizeof packet);

  if (length == 0)
    return;

  for (int i = 0; i < n->peerCount; ++i)
    if (sendto(n->udp, packet, length, MSG_DONTWAIT,
               (struct sockaddr *)&n->peer[i], n->peerLength[i]) >= 0)
      n->sent++;
}

/** What waits on a socket, taken: touched, and from here sent on. */
static void drain(notify_t *n, int fd, int fromPeer) {

  boxid_t ids[DRAIN];
  size_t count = 0;

  while (count < DRAIN) {

    char packet[160];
    ssize_t got = recv(fd, packet, sizeof packet - 1, MSG_DONTWAIT);
    boxid_t id;
    int known = 0;

    if (got < 0)
      break;

    n->received++;

    if (!idOfPacket(n, packet, (size_t)got, fromPeer, id))
      continue;

    /* a burst of saves into one mailbox is one touch */
    for (size_t i = 0; i < count && !known; ++i)
      known = strcmp(ids[i], id) == 0;

    if (!known)
      memcpy(ids[count++], id, sizeof(boxid_t));
  }

  touchIds(n, ids, count);

  if (!fromPeer)
    for (size_t i = 0; i < count; ++i)
      forward(n, ids[i]);
}

/* ---------------------------------------------------------------- peers */

typedef struct {
  notify_t *n;
  struct sockaddr_storage peer[MAX_PEERS];
  socklen_t peerLength[MAX_PEERS];
  int count;
} resolve_t;

static void resolveWork(void *raw) {

  resolve_t *r = raw;
  char *list = strdup(r->n->peers);
  char *save = NULL;

  if (list == NULL)
    return;

  for (char *name = strtok_r(list, ",", &save); name != NULL;
       name = strtok_r(NULL, ",", &save)) {

    struct addrinfo hints, *found = NULL;
    char port[16];
    char *colon = strrchr(name, ':');

    /* name:port, but not the colons of an IPv6 address */
    if (colon != NULL && strchr(name, ':') == colon) {
      *colon = '\0';
      snprintf(port, sizeof port, "%s", colon + 1);
    } else {
      snprintf(port, sizeof port, "%d", r->n->port);
    }

    memset(&hints, 0, sizeof hints);
    hints.ai_family = r->n->family == AF_INET ? AF_INET : AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;

    if (getaddrinfo(name, port, &hints, &found) != 0)
      continue;

    for (struct addrinfo *a = found; a != NULL && r->count < MAX_PEERS;
         a = a->ai_next) {

      struct sockaddr_storage *to = &r->peer[r->count];

      memset(to, 0, sizeof *to);

      if (r->n->family == AF_INET6 && a->ai_family == AF_INET) {
        /* the dual-stack socket reaches IPv4 as ::ffff:a.b.c.d */
        struct sockaddr_in *v4 = (struct sockaddr_in *)a->ai_addr;
        struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)to;
        v6->sin6_family = AF_INET6;
        v6->sin6_port = v4->sin_port;
        v6->sin6_addr.s6_addr[10] = 0xff;
        v6->sin6_addr.s6_addr[11] = 0xff;
        memcpy(&v6->sin6_addr.s6_addr[12], &v4->sin_addr, 4);
        r->peerLength[r->count++] = sizeof *v6;
      } else if (a->ai_family == r->n->family) {
        memcpy(to, a->ai_addr, a->ai_addrlen);
        r->peerLength[r->count++] = a->ai_addrlen;
      }
    }

    freeaddrinfo(found);
  }

  free(list);
}

static void resolve(notify_t *n) {

  resolve_t r = {.n = n};

  if (n->peers == NULL)
    return;

  meta_offload(resolveWork, &r);

  /* a name that does not resolve for a moment keeps the peers it had */
  if (r.count == 0 && n->peerCount > 0)
    return;

  memcpy(n->peer, r.peer, sizeof r.peer);
  memcpy(n->peerLength, r.peerLength, sizeof r.peerLength);
  n->peerCount = r.count;
}

/* -------------------------------------------------------------- polling */

static void dropConnection(notify_t *n) {
  if (n->conn != NULL) {
    PGconn *conn = n->conn;
    n->conn = NULL;
    conn.close();
  }
}

/**
 * The mailboxes there are files of, against the database: a file touched
 * when its mailbox's highest_modseq moved since the last look, when it is
 * new here, or when the mailbox is gone. 0, or -1 when the database could
 * not be asked (the last look is kept, nothing is lost).
 */
static int pollDatabase(notify_t *n, int sweep) {

  listing_t l = {.n = n, .sweep = sweep};
  seen_t *now = NULL;
  boxid_t *touch = NULL;
  size_t touches = 0;
  int answer = -1;

  meta_offload(listWork, &l);

  if (l.failed)
    goto done;

  if (l.count > 0) {
    now = calloc(l.count, sizeof *now);
    touch = calloc(l.count, sizeof *touch);
    if (now == NULL || touch == NULL)
      goto done;
  }

  qsort(l.ids, l.count, sizeof(boxid_t), byId);

  for (size_t i = 0; i < l.count; ++i) {
    memcpy(now[i].id, l.ids[i], sizeof(boxid_t));
    now[i].modseq = -1;
  }

  if (l.count > 0 && n->db == NULL) {
    answer = 0;
    goto done;
  }

  if (l.count > 0 && n->conn == NULL) {
    n->conn = meta_pgOpen(n->db);
    if (n->conn == NULL || PQstatus(n->conn) != CONNECTION_OK) {
      fprintf(stderr, "s3box-notify: %s",
              n->conn != NULL ? PQerrorMessage(n->conn) : "out of memory\n");
      dropConnection(n);
      goto done;
    }
  }

  for (size_t from = 0; from < l.count; from += POLL_CHUNK) {

    size_t to = from + POLL_CHUNK < l.count ? from + POLL_CHUNK : l.count;
    char *list = malloc((to - from) * 37 + 1);
    PGresult *rows;
    size_t at = 0;

    if (list == NULL)
      goto done;

    for (size_t i = from; i < to; ++i) {
      memcpy(list + at, l.ids[i], 36);
      at += 36;
      list[at++] = i + 1 < to ? ',' : '\0';
    }

    {
      PGconn *conn = n->conn;
      const char *ids = list;
      sql_t query = SQL`select id::string, highest_modseq from mailboxes
                        where id = any(string_to_array(${ids}, ',')::uuid[])`;
      rows = conn.ask(&query);
    }

    free(list);

    if (rows == NULL || meta_pgFailed(rows)) {
      fprintf(stderr, "s3box-notify: polling: %s",
              rows != NULL ? PQresultErrorMessage(rows)
                           : PQerrorMessage(n->conn));
      if (rows != NULL)
        PQclear(rows);
      dropConnection(n);
      goto done;
    }

    for (int row = 0; row < PQntuples(rows); ++row) {
      seen_t *s = bsearch(PQgetvalue(rows, row, 0), now, l.count,
                          sizeof *now, byId);
      if (s != NULL)
        s->modseq = atoll(PQgetvalue(rows, row, 1));
    }

    PQclear(rows);
  }

  /* new here, moved on, or gone: someone may be waiting for it */
  for (size_t i = 0; i < l.count; ++i) {
    seen_t *before =
        bsearch(now[i].id, n->seen, n->seenCount, sizeof *now, byId);
    if (before == NULL || before->modseq != now[i].modseq)
      memcpy(touch[touches++], now[i].id, sizeof(boxid_t));
  }

  touchIds(n, touch, touches);

  free(n->seen);
  n->seen = now;
  n->seenCount = l.count;
  now = NULL;
  n->polls++;
  answer = 0;

done:
  free(now);
  free(touch);
  free(l.ids);
  return answer;
}

/* ----------------------------------------------------------------- main */

static int openSockets(notify_t *n) {

  struct sockaddr_un local;
  char path[sizeof local.sun_path];
  struct epoll_event event;
  int off = 0;

  /* the mail processes' way in */
  if (snprintf(path, sizeof path, "%s/" SOCKET_NAME, n->dir) >=
      (int)sizeof path) {
    fprintf(stderr, "s3box-notify: %s is too long a path\n", n->dir);
    return -1;
  }

  memset(&local, 0, sizeof local);
  local.sun_family = AF_UNIX;
  memcpy(local.sun_path, path, strlen(path));
  unlink(path);

  n->local = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (n->local < 0 ||
      bind(n->local, (struct sockaddr *)&local, sizeof local) < 0 ||
      chmod(path, 0666) < 0) {
    fprintf(stderr, "s3box-notify: %s: %s\n", path, strerror(errno));
    return -1;
  }

  /* the other hosts': dual stack where there is IPv6, IPv4 otherwise */
  n->family = AF_INET6;
  n->udp = socket(AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);

  if (n->udp >= 0) {
    struct sockaddr_in6 any;
    memset(&any, 0, sizeof any);
    any.sin6_family = AF_INET6;
    any.sin6_port = htons((unsigned short)n->port);
    any.sin6_addr = in6addr_any;
    setsockopt(n->udp, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof off);
    if (bind(n->udp, (struct sockaddr *)&any, sizeof any) < 0) {
      close(n->udp);
      n->udp = -1;
    }
  }

  if (n->udp < 0) {
    struct sockaddr_in any;
    n->family = AF_INET;
    memset(&any, 0, sizeof any);
    any.sin_family = AF_INET;
    any.sin_port = htons((unsigned short)n->port);
    any.sin_addr.s_addr = htonl(INADDR_ANY);
    n->udp = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (n->udp < 0 ||
        bind(n->udp, (struct sockaddr *)&any, sizeof any) < 0) {
      fprintf(stderr, "s3box-notify: udp port %d: %s\n", n->port,
              strerror(errno));
      return -1;
    }
  }

  /* one descriptor to wait on for both */
  n->events = epoll_create1(EPOLL_CLOEXEC);
  if (n->events < 0)
    return -1;

  memset(&event, 0, sizeof event);
  event.events = EPOLLIN;
  event.data.fd = n->local;
  if (epoll_ctl(n->events, EPOLL_CTL_ADD, n->local, &event) < 0)
    return -1;
  event.data.fd = n->udp;
  if (epoll_ctl(n->events, EPOLL_CTL_ADD, n->udp, &event) < 0)
    return -1;

  return 0;
}

static void *notifier(void *raw) {

  notify_t *n = raw;
  long now = meta_monotonicMs();
  long nextPoll = now, nextResolve = now, nextSweep = now + SWEEP_MS;
  long backoff = n->pollMs;

  fprintf(stderr, "s3box-notify: on %s and udp port %d%s%s, polling %s\n",
          n->dir, n->port, n->peers != NULL ? ", peers " : "",
          n->peers != NULL ? n->peers : "",
          n->db != NULL ? "the database" : "nothing (no S3BOX_DB)");

  for (;;) {

    long until = nextPoll < nextResolve ? nextPoll : nextResolve;

    if (meta_readableUntil(n->events, until) >= 0) {
      drain(n, n->local, 0);
      drain(n, n->udp, 1);
    }

    now = meta_monotonicMs();

    if (now >= nextResolve) {
      resolve(n);
      nextResolve = now + RESOLVE_MS;
    }

    if (now >= nextPoll) {
      int sweep = now >= nextSweep;
      if (pollDatabase(n, sweep) == 0) {
        backoff = n->pollMs;
        if (sweep)
          nextSweep = now + SWEEP_MS;
      } else if (backoff < 60000) {
        backoff *= 2;
      }
      nextPoll = meta_monotonicMs() + backoff;
    }
  }

  return NULL;
}

static int readSecret(notify_t *n, const char *file) {

  FILE *in = fopen(file, "r");
  size_t got;

  if (in == NULL) {
    fprintf(stderr, "s3box-notify: %s: %s\n", file, strerror(errno));
    return -1;
  }

  got = fread(n->secret, 1, sizeof n->secret, in);
  fclose(in);

  while (got > 0 &&
         (n->secret[got - 1] == '\n' || n->secret[got - 1] == '\r'))
    got--;

  if (got == 0) {
    fprintf(stderr, "s3box-notify: %s is empty\n", file);
    return -1;
  }

  n->secretLength = got;
  return 0;
}

static void usage(void) {
  fprintf(stderr,
          "usage: s3box-notify [--dir DIR] [--port N] [--peers NAME[:PORT],...]\n"
          "                    [--secret-file FILE] [--poll-seconds N]\n"
          "                    [--max-age-days N]\n"
          "  S3BOX_DB: libpq conninfo, for polling\n");
}

int main(int argc, char **argv) {

  static const struct option options[] = {
      {"dir", required_argument, NULL, 'd'},
      {"port", required_argument, NULL, 'p'},
      {"peers", required_argument, NULL, 'P'},
      {"secret-file", required_argument, NULL, 's'},
      {"poll-seconds", required_argument, NULL, 'i'},
      {"max-age-days", required_argument, NULL, 'a'},
      {"help", no_argument, NULL, 'h'},
      {NULL, 0, NULL, 0},
  };
  static notify_t n;
  const char *secretFile = NULL;
  int option;
  task run;

  n.db = getenv("S3BOX_DB");
  if (n.db != NULL && n.db[0] == '\0')
    n.db = NULL;
  n.dir = "/run/s3box-notify";
  n.port = 24250;
  n.pollMs = 10000;
  n.maxAgeDays = 7;
  n.local = n.udp = n.events = -1;

  while ((option = getopt_long(argc, argv, "d:p:P:s:i:a:h", options, NULL)) !=
         -1) {
    switch (option) {
    case 'd':
      n.dir = optarg;
      break;
    case 'p':
      n.port = atoi(optarg);
      break;
    case 'P':
      n.peers = optarg[0] != '\0' ? optarg : NULL;
      break;
    case 's':
      secretFile = optarg;
      break;
    case 'i':
      n.pollMs = atol(optarg) * 1000;
      break;
    case 'a':
      n.maxAgeDays = atol(optarg);
      break;
    default:
      usage();
      return option == 'h' ? 0 : 64;
    }
  }

  if (n.maxAgeDays < 1 || n.pollMs < 1000 || n.port <= 0 || n.port > 65535) {
    usage();
    return 64;
  }

  if (secretFile != NULL && readSecret(&n, secretFile) < 0)
    return 1;

  /* Dovecot's mail processes make files here: one for all of them */
  if (mkdir(n.dir, 0755) < 0 && errno != EEXIST) {
    fprintf(stderr, "s3box-notify: mkdir %s: %s\n", n.dir, strerror(errno));
    return 1;
  }

  if (openSockets(&n) < 0)
    return 1;

  go run notifier(&n);
  join run;
  return 1;
}
