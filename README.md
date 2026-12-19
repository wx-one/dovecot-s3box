# dovecot-s3box

**Mail storage in S3 for Dovecot 2.4: messages as objects, everything that changes as rows in CockroachDB
(or PostgreSQL), and any number of Dovecot hosts serving the same mailbox at once.**

[![CI](https://github.com/wx-one/dovecot-s3box/actions/workflows/ci.yml/badge.svg)](https://github.com/wx-one/dovecot-s3box/actions/workflows/ci.yml)
[![License: EUPL-1.2](https://img.shields.io/badge/license-EUPL--1.2-blue)](LICENSE)
[![Image](https://img.shields.io/badge/image-ghcr.io%2Fwx--one%2Fdovecot--s3box-blue?logo=github)](https://github.com/wx-one/dovecot-s3box/pkgs/container/dovecot-s3box)
[![Sponsor](https://img.shields.io/badge/sponsor-%E2%9D%A4-ea4aaa?logo=githubsponsors)](https://github.com/sponsors/wx-one)

## Made by WX-ONE and WizardTales

<p>
  <a href="https://wx1.eu">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="docs/assets/logos/wx-one-dark.svg">
      <img alt="WX-ONE" src="docs/assets/logos/wx-one.svg" height="90">
    </picture>
  </a>
  &nbsp;&nbsp;&nbsp;
  <a href="https://wizardtales.com">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="docs/assets/logos/wizardtales-dark.svg">
      <img alt="WizardTales" src="docs/assets/logos/wizardtales.svg" height="90">
    </picture>
  </a>
</p>

dovecot-s3box is developed by [WizardTales](https://wizardtales.com) for the
[WX-ONE](https://wx1.eu) cloud platform. If you depend on it, please consider
[sponsoring its development](https://github.com/sponsors/wx-one).

## What it is

Dovecot keeps a mailbox on one host's disk, and scaling it out means
assigning every user to a host (a director or proxy) and replicating those
disks. dovecot-s3box removes the disk from the picture. Any Dovecot host can
serve any user, at the same moment as any other host, behind a plain load
balancer: an IMAP session on one host and a delivery on another see each
other's changes as if they were on one machine.

```
  MX / clients ──► load balancer ──► Dovecot  Dovecot  Dovecot …   (identical, stateless)
                                        │        │        │
                                        ├──── CockroachDB ─────  UIDs, flags, modseqs, expunges
                                        └──── S3 ──────────────  the messages, written once
```

It is written in meta (see [NOTICE](NOTICE)) and loaded into an unmodified
Dovecot 2.4 as plugins. Two parts, each usable on its own:

1. **`fs-s3`** – a lib-fs driver. Everything Dovecot already puts through
   lib-fs can live in S3 with it, above all the attachments of sdbox and
   mdbox (`mail_ext_attachment`).
2. **`s3box`** – a mail storage. Messages are objects in S3; everything that
   changes – mailboxes, UIDs, flags, keywords, modseqs, expunges – is rows in
   CockroachDB or PostgreSQL. Dovecot's index on each host is only a cache of those rows.
   Any number of hosts serve the same mailbox at once, and losing a host, or
   its disk, loses nothing.

## fs-s3

A Dovecot plugin like any other: `fs_driver = s3` makes Dovecot load
`libfs_s3.so` from its module directory. A second, tiny module in
`settings/` declares the `fs_s3_*` settings to the config process, so
doveconf knows them without loading the driver.

```
mail_driver = sdbox
mail_ext_attachment_path = attachments
mail_ext_attachment_min_size = 128k

mail_ext_attachment {
  fs s3 {
    fs_s3_url = https://s3.example.com        # endpoint, without the bucket
    fs_s3_bucket = mail
    fs_s3_region = eu-central-1               # default us-east-1
    fs_s3_access_key = ...
    fs_s3_secret_key = ...
    fs_s3_virtual_host = no                   # yes: bucket.host/key
    fs_s3_prefix =                            # put in front of every key
    fs_s3_connect_timeout = 10s
    fs_s3_stall_timeout = 60s
  }
}
```

| lib-fs                | S3                                                 |
|-----------------------|----------------------------------------------------|
| read                  | GET                                                |
| write                 | PUT, once the write is finished                    |
| stat, exists          | HEAD, once per file                                |
| metadata              | `x-amz-meta-*`, values percent-escaped             |
| copy                  | server-side copy, metadata kept or replaced        |
| rename                | server-side copy, then DELETE                      |
| delete                | DELETE; a missing object is not an error           |
| iter, iter dirs       | ListObjectsV2 with `/` as delimiter, every page    |

Paths are keys one to one behind `fs_s3_prefix`. Errors come back as errno:
404 is ENOENT, 403 EACCES, anything else EIO, with S3's code in the message.

### How it runs

lib-fs calls a driver and waits for the answer. The driver answers each call
the way Dovecot answers its own synchronous calls: an ioloop of its own, run
until the work is done. The work is a meta task doing the S3 call with
`meta_s3.h` (SigV4, both address styles, over `meta_fetch`/libcurl);
`src/host.c` hands the task runtime's waits to that ioloop – a descriptor
to `io_add`, a sleep to `timeout_add_short`, a wake from another thread to an
eventfd. Nothing blocks outside the loop.

The whole object is held in memory while it is read or written. That suits
attachments and ordinary messages; streaming and multipart uploads are still
to come.

## s3box

```
mail_plugins {
  s3box = yes
}
mail_driver = s3box
mail_path = %{home}/s3box          # the local index cache; may be lost any time
s3box_db = host=crdb.example.com port=26257 user=mail dbname=s3box sslmode=verify-full
s3box_notify_dir = /run/s3box-notify   # IDLE pushed, with s3box-notify running
#s3box_index_snapshot = 50000       # big indexes go to S3 for the next host

s3box {
  fs s3 {
    fs_s3_url = https://s3.example.com
    fs_s3_bucket = mail
    fs_s3_access_key = ...
    fs_s3_secret_key = ...
  }
}
```

`lib20_s3box_plugin.so` carries the s3 fs in it, so `fs s3` works in the
`s3box { }` filter without loading `libfs_s3.so` as well; any other lib-fs
driver works there too.

`s3box_db` is libpq's: more than one host (`host=a,b,c port=...`) is tried
in order, so one node of a CockroachDB cluster down costs a connect.
Without `connect_timeout` in it s3box adds `connect_timeout=10`, and every
statement gets `statement_timeout = 60s` unless the connection sets its
own: a process waiting on the database cannot be stopped meanwhile.

### CockroachDB or PostgreSQL

s3box runs on either: the same schema, the same statements, the same test
suite in the CI. Every transaction is serializable on both, and both answer
a conflict with 40001, which s3box retries.

- **PostgreSQL** is the simpler start: one database you may already run,
  with a replica for failover. Its writes go through one primary, so that
  primary is where s3box stops scaling – and losing it means a failover
  before mail moves again.
- **CockroachDB** is the one to scale out on: writes are spread over all its
  nodes, a node lost costs the hosts on it a reconnect and nothing more, and
  more mail means more nodes rather than a bigger primary. This is what
  s3box is built and measured against (see [How far it goes](#how-far-it-goes)).

### Where things are

| what                               | where                                   |
|------------------------------------|-----------------------------------------|
| a message, byte for byte as saved  | object `m/<guid>`, written once         |
| mailbox: name, uid_validity, next_uid, highest_modseq | `mailboxes` row |
| message: uid, flags, keywords, modseq, dates, size, expunged | `messages` row |
| how many rows point at an object   | `blobs` row, deleted with the last one  |
| subscriptions                      | `subscriptions` rows                    |
| the last uid_validity a user got   | `uid_validities` row: a mailbox made again gets a new one |
| a mailbox's ACL (`acl_driver = s3box`) | `acls` row, the lines of a dovecot-acl file |
| METADATA, the sharing map, other dicts (`dict s3box`) | `dict` rows   |
| everything else Dovecot keeps      | the local index, rebuilt on demand      |
| the index of a big mailbox, for the next host | object `i/<mailbox id>` |

Every change runs as one serializable transaction in the database and moves
the mailbox's `highest_modseq` on, retried when CockroachDB reports a
conflict (40001). That gives the changes of one mailbox one order across all
hosts.

- **Save**: the object is uploaded while the message is saved; at commit, all
  messages of the transaction get their UIDs in one database transaction
  per thousand. Two hosts saving into one mailbox at once get UIDs that do
  not collide. A transaction that fails leaves no rows, and its objects are
  deleted. A save that asks for UIDs (dsync does) gets them when none at or
  past the first has been given out. When the node a COMMIT went to dies
  under it, whether it committed is unknown: the retry looks for the first
  message before it saves again, so nothing is saved twice.
- **Delivery**: a mailbox opened to save into and nothing else (LMTP, LDA,
  `APPEND` to a mailbox not selected, `doveadm save`) is not synced: the
  save goes to the database, the index learns of it at the next sync. A
  delivery into a mailbox of half a million messages on a host that never
  had it does not load them.
- **STATUS** of a mailbox not open: from the database, its row and two
  counts in one statement – no index built for it.
- **Copy, move**: a new row for the same object. Nothing is read or written in
  S3.
- **Flags, keywords**: written as changes, not as the new value: `\Seen` set
  on one host and `\Flagged` set on another at the same moment both stay.
- **Expunge**: the row is marked expunged at a new modseq, so other hosts see
  it go. The object is deleted once no row needs it.
- **Sync**: whatever this host's clients changed goes to the database; then
  every row past the modseq this index last saw comes back and is applied.
  An index that is new, lost, from another mailbox of the same name, or of
  another uid_validity is reset and rebuilt from the rows, flags and all.
  `doveadm force-resync` does the same on purpose. Changes go in one
  statement per kind, not one per message, in transactions of a thousand
  messages: past a few thousand rows CockroachDB keeps a transaction's
  locks as ranges, and what touches those rows next waits a minute while
  they are resolved. A rebuilt index of a thousand messages or more is
  written out whole, so the processes that open it next do not read the
  rebuild back from the log.
- **Index snapshots**: a host that rebuilt an index of at least
  `s3box_index_snapshot` messages (default 50 000, 0 off) leaves it in S3 as
  `i/<mailbox id>`; a host with no index of that mailbox starts from it and
  pulls only what changed since. One that pulled a quarter of that on top
  replaces it. A snapshot that is wrong for any reason costs a rebuild, as
  having none would.
- **Modseqs**: the database's, and Dovecot's are made the same – each
  database change moves a mailbox's `highest_modseq` on by 65 536, and after
  a sync every pulled message gets its database modseq in the index. A
  CONDSTORE/QRESYNC client sees the same modseqs on every host. A host that
  got ahead locally lifts the database past itself first.
- **Mailboxes**: create, rename (with the children) and delete go to the
  database first. Every listing starts with the database: a mailbox another
  host created a moment ago is in the next `LIST`, one it deleted is not.
- **Subscriptions**: in the database; the local file is made to match before
  each listing.
- **IDLE**: with `s3box_notify_dir` set and `s3box-notify` running beside
  Dovecot, an idling session hears of another host's change within
  milliseconds (see below); a session asks the database every 60 seconds
  besides. Without them it reads its mailbox's row every 5 seconds – one
  lookup by primary key.

### s3box-notify

One per host (per pod), beside Dovecot. An idling session makes a file
named after its mailbox in `s3box_notify_dir` and watches it with inotify;
s3box-notify empties the file when the mailbox changed, wherever:

- **here**: a mail process that changed a mailbox (a save, flags,
  expunges, a delete) sends one datagram after the commit to
  `<dir>/.socket`, not waited for. s3box-notify touches the file here and
  sends the word on over UDP to every peer.
- **there**: a datagram from a peer touches the file here. Nothing received
  is sent on.
- **lost**: datagrams are not acknowledged. So every `--poll-seconds` (10)
  it asks the database, in one statement per thousand, for the mailboxes
  there are files of, and touches those whose `highest_modseq` moved. A
  session asks for itself every 60 seconds besides, should s3box-notify not
  run at all.

```
S3BOX_DB='host=... dbname=s3box' build/s3box-notify --dir /run/s3box-notify \
  --port 24250 --peers s3box-notify.mail.svc:24250 --secret-file /etc/s3box/notify
```

`--peers` are names resolved every 30 seconds, every address of each a
peer – in Kubernetes a headless Service gives every pod; itself among them
does no harm. With `--secret-file` every datagram between hosts carries an
HMAC-SHA256 and one without the right one is dropped; without, a forged
datagram can only make a session sync for nothing. Each change is one
datagram of about 110 bytes per host. It runs as the user the mail
processes run as, so it can write their files, and removes files untouched
for `--max-age-days` (7). No CDC, changefeed or cluster setting is needed.

### Metrics

Every database transaction is an event, `s3box_db_finished`, with `what`
(`db append`, `db push`, `db pull`, `db status`, ...), its duration,
`attempts` (more than one: conflicts retried) and `error_code` when it
failed. With `log_debug = event=s3box_db_finished` the duration is in the
log line. For Dovecot's statistics:

```
metric s3box_db {
  filter = event=s3box_db_finished
  group_by what {
  }
}
metric s3box_index_rebuilt {
  filter = event=s3box_index_rebuilt
}
```

`s3box_index_rebuilt` carries `messages`; `s3box_index_snapshot_stored` and
`s3box_index_snapshot_fetched` carry `bytes`. With an `inet_listener http`
on `service stats` they are on its `/metrics`, for Prometheus
(`deploy/kubernetes.yaml` has it on port 9900).

### ACLs, shared folders, METADATA

Dovecot's `vfile` ACL driver and `file` dict keep their data beside the
index, on one host. s3box brings both into its database:

```
mail_plugins {
  acl = yes
  s3box = yes
}
acl_driver = s3box
acl_sharing_map {                    # who shares what with whom
  dict s3box {
  }
}
mail_attribute {                     # IMAP METADATA
  dict s3box {
  }
}

namespace shared {
  type = shared
  separator = /
  prefix = shared/$user/
  mail_driver = s3box
  mail_path = %{owner_home}/s3box    # the owner's mail, this host's cache
  list = children
  subscriptions = no
}
```

An ACL change on one host counts on every other at once, and two hosts
changing one ACL at the same moment both count (a version per ACL, written
only if it is still the one read). A shared folder is the owner's rows,
read and written by whoever the ACL lets; the owner name, not the user
logged in, picks them. A shared namespace needs the owner from the userdb,
so `%{owner_home}` must come from it.

`dict s3box` works anywhere Dovecot takes a dict – last-login, quota
clone, ... – with nothing to run beside the database. It uses the
connection of `s3box_db`.

### Quota

`quota_driver = count` counts from the index, which every host fills from
the same rows: a limit holds across hosts.

### The janitor

Some things are left on purpose: an expunged message stays a row so hosts
that sync later learn of it, and an object whose upload finished but whose
commit never came (a crash between the two) stays in the bucket.
`build/s3box-janitor` removes them; run it from cron on one host:

```
S3BOX_DB='host=... dbname=s3box' S3BOX_S3_URL=https://s3.example.com \
S3BOX_S3_BUCKET=mail S3BOX_S3_ACCESS_KEY=... S3BOX_S3_SECRET_KEY=... \
  build/s3box-janitor [--dry-run] [--tombstone-days 30] [--grace-hours 24] \
                      [--workers 8]
```

Tombstones older than `--tombstone-days` go, and their mailbox remembers the
newest modseq removed: an index that last synced before that compares
itself with the database whole instead of trusting what it missed. Blob
rows nothing points at go with their objects, and objects under `m/` with no
blob row go once they are older than `--grace-hours`. Index snapshots of
mailboxes that are gone go too. Tombstones are removed by `--workers`
connections at once, one mailbox per transaction each.

UIDs are 32 bits and IMAP never gives one out twice in a uid_validity. A
mailbox past half of them – 2³¹, a billion saves – the janitor makes again:
a new id and uid_validity, its live messages (up to 100 000) with UIDs from
1, flags, keywords and METADATA moved over, in one transaction; the old one
is hidden and its rows removed in batches. Every host rebuilds its index,
every client loads the mailbox again, once. A save that would go past the
last UID is refused rather than wrapped.

### The schema

`build/s3box-migrate` holds the migrations (meta-db-migrate, `db/`):

```
cd db && ../build/s3box-migrate up       # db/database.json, or DATABASE_URL
```

The image has it as well, for CockroachDB and PostgreSQL alike:

```
docker run --rm -e DATABASE_URL='postgresql://root@crdb:26257/s3box?sslmode=verify-full' \
  ghcr.io/wx-one/dovecot-s3box:0.1.1 s3box-migrate up
docker run --rm -e DATABASE_URL='postgresql://s3box@pg:5432/s3box?sslmode=verify-full' \
  ghcr.io/wx-one/dovecot-s3box:0.1.1 s3box-migrate up
```

Run it before a new version of the plugin goes out; `s3box-migrate status`
says what is pending. Any number may run at once: one takes the database's
migration lock and migrates, the others wait and then find nothing to do.
On Kubernetes every pod does it before Dovecot starts (below).

### Moving users onto s3box

dsync copies a user from any storage Dovecot reads, keeping UIDs,
uid_validity, flags, keywords and subscriptions – clients keep their
caches. With the s3box configuration, from the old mail:

```
doveadm backup -u user -R maildir:/old/home/user/Maildir
```

Again as often as needed until the switch – the old server is the only one
written to until then; each run copies what changed. Both sides need the
same hierarchy separator: if the old one uses `.`, set `separator = /` in
the old server's namespace before the first run. For a remote old server
`doveadm backup -R -u user tcp:old-host:12345` (doveadm-server there).
`test/migrate.sh` does this with a Maildir.

### Running it on Kubernetes

The image `ghcr.io/wx-one/dovecot-s3box` (built by `Dockerfile`, signed
with cosign, with an SBOM attached) has Dovecot 2.4 with s3box,
`s3box-notify`, `s3box-janitor` and `s3box-migrate`;
`deploy/kubernetes.yaml` runs it: any number
of identical Dovecot pods (the index an `emptyDir`), a `notify` container
in each finding the others through a headless Service, a Service for IMAP
and one for LMTP – any pod takes any user –
and the janitor as a CronJob. An init container runs `s3box-migrate up`
before Dovecot starts, so a rollout migrates before the first new pod
serves; it connects with a user of its own that may change the schema
(Secret `s3box-migrate`), Dovecot with one that need not. Secrets (database, S3 keys, users) come from
Secrets; the file says which.

### Many logins

Dovecot CE starts a process for every IMAP connection, and each opens its
own connection to the database and to S3; a closed one keeps its port for a
minute (TIME_WAIT). Three hundred logins a second on one host used up the
28 000 ports Linux has for them by default, and S3 could not be reached for
seconds. So:

- `service imap { restart_request_count = 1000 }` (and the same for
  `lmtp`): a process serves one connection after another and keeps its
  connections. `deploy/kubernetes.yaml` has it.
- `net.ipv4.ip_local_port_range = 1024 65000` - a safe sysctl in Kubernetes,
  set in the pod's `securityContext` there.
- `net.ipv4.tcp_tw_reuse = 1` lets a new connection take the port of one in
  TIME_WAIT; in Kubernetes the kubelet has to allow it
  (`--allowed-unsafe-sysctls`).

Every host has ports of its own: in Kubernetes every pod has its own address.

### How far it goes

Measured on one laptop, CockroachDB single node in Docker (a write ~1 ms,
a transaction ~20 ms) and MinIO, every time including the process start
(`test/bench.sh`, `test/load.sh`):

| messages in the mailbox | 10 000 | 100 000 | 300 000 |
|---|---|---|---|
| STATUS, host never had it | 110 ms | 306 ms | 164 ms (from the database) |
| delivery, host never had it | 120 ms | 274 ms | 115 ms (no sync) |
| SELECT, host never had it | 117 ms | 318 ms | 641 ms (and the snapshot stored) |
| SELECT, from the snapshot | – | – | 72 ms |
| SELECT, index there | 67 ms | 105 ms | 40 ms |

The first two columns are before STATUS from the database, delivery without
sync and snapshots; the last is after.

Saves into one mailbox are one at a time – IMAP wants UIDs to grow in the
order they become visible – about 11 a second from eight sessions on two
hosts here, where each holds the mailbox's row for a transaction of ~70 ms
(a real cluster's disks are several times faster). Into different
mailboxes they do not wait on each other: 123 a second from 16 sessions,
bounded by the laptop. `test/cluster.sh` kills the CockroachDB node a
session is connected to while another host saves without pause: nothing is
lost, nothing saved twice, the session goes on.

### Limits

- Without s3box-notify, IDLE learns of another host's changes by asking
  every 5 seconds.
- Saves into one mailbox are serial (above).
- A mailbox past 2³¹ UIDs with more than 100 000 live messages is not
  renumbered by the janitor; it says so.
- Flags in a shared folder are the folder's, the same for everyone who sees
  it: s3box has no private `\Seen` per user (Dovecot's `indexpvt`), which
  would be one host's alone.
- `dict s3box` has no expiry scan; `atomic_inc` needs an integer value.
- `\Recent` is each host's: a message is recent for the first session on
  every host that sees it, not only for the first session anywhere, and
  STATUS RECENT on one host does not know of sessions on another. IMAP4rev2
  (RFC 9051) dropped `\Recent`; clients do not rely on it.

## Building

Needs the metalang compiler (`META`, see [NOTICE](NOTICE)), libcurl,
libcrypto, libpq and libssl, an installed Dovecot 2.4 with its headers
(`DOVECOT`), and meta-db-migrate (`DBM`) for the schema. Everything builds on
Ubuntu 24.04, which the compiler is built for:

```
# metalang: the compiler and runtime from the image ci/meta-image names
container=$(docker create "$(cat ci/meta-image)")
sudo docker cp "$container:/opt/meta" /opt/meta && docker rm "$container"
sudo ci/dbm.sh /opt/dbm               # meta-db-migrate, from its release
make dovecot                          # Dovecot 2.4.5 from source, in .deps/dovecot

export CPATH=/usr/include/postgresql
make DBM=/opt/dbm/opt/meta-db-migrate DBM_META_ROOT=/opt/dbm/opt/meta
make install                          # into $(DOVECOT)/lib/dovecot
```

`make` builds `build/libfs_s3.so`, `build/lib20_s3box_plugin.so`, their
`settings/` modules, `build/s3box-migrate`, `build/s3box-janitor` and
`build/s3box-notify`. Paths of your own go into `config.mk`. Or all of it in
an image:

```
docker build --build-arg META_IMAGE="$(cat ci/meta-image)" -t dovecot-s3box .
```

Each module exports its Dovecot entry points and nothing else (a version
script), so the plugin and `libfs_s3.so` – each with its own copy of the meta
runtime – can be loaded into one process.

## Testing

`test/run.sh` runs `doveadm fs` against an S3 endpoint in both address
styles, checks that a wrong secret is refused, then saves a message with a
300k attachment into an sdbox, reads it back byte for byte and checks that
the attachment is an object in the bucket and not on disk.

`test/s3box.sh` runs two hosts – two configurations, each with its own index
directory – against one database and one bucket: saves on one read on the
other, flags and keywords both ways and both at once, ten saves at once from
both hosts, copy and move without new objects, expunges and when the object
goes, an index thrown away and rebuilt, `force-resync`, rename with children,
delete, a 50 message import, modseqs equal on both hosts, subscriptions,
a `LIST` in a session showing what the other host just created, IMAP IDLE
on one host hearing of a save on the other, the janitor, quota across
hosts, ACLs and METADATA set on one host and read on the other, and a
folder Alice shares on one host that Bob reads, writes to once allowed, and
loses when she takes it back on the other – checked over IMAP, since
doveadm passes ACLs by design. Then STATUS and a delivery on a host without
an index, STATUS in a session while the other host saves, an index snapshot
stored, used and found broken, flags and expunges on 2500 messages, a
mailbox running out of UIDs and renumbered, IDLE on one host told of a
save on the other by two s3box-notify, and, with the datagram dropped, by
polling.

`test/cluster.sh` starts a CockroachDB cluster of three in Docker and kills
a node under two saving hosts. `test/migrate.sh` moves a Maildir onto s3box
with dsync. `test/load.sh` and `test/bench.sh` measure (see their heads for
the knobs).

A CockroachDB and a MinIO for them, in Docker, with the bucket, the
database and its schema (`make` first):

```
ci/services.sh <minio-image>    # MinIO publishes no images any more: build one
                                # (.github/actions/minio), or have a container
                                # dms3-minio running already
make test                       # install, then test/run.sh and test/s3box.sh
```

`DMS3_URL`, `DMS3_VHOST_URL`, `DMS3_BUCKET`, `DMS3_KEY`, `DMS3_SECRET` and
`S3BOX_DB` (libpq conninfo) point them elsewhere; `DMS3_KEEP=1` keeps their
files. The same on PostgreSQL:

```
ci/postgres.sh                  # dms3-pg on port 25432, with the schema
S3BOX_DB='host=127.0.0.1 port=25432 user=postgres dbname=s3box sslmode=disable' \
SQL='docker exec dms3-pg psql -U postgres -d s3box -At -c' test/s3box.sh
```

The CI runs both on every pull request.

## Contributing and security

See [CONTRIBUTING.md](CONTRIBUTING.md). Security issues go to
[security-ingress@wx1.de](mailto:security-ingress@wx1.de) or GitHub's private
vulnerability reporting, never a public issue: see [SECURITY.md](SECURITY.md).

## License

dovecot-s3box is licensed under the [EUPL-1.2](LICENSE). [NOTICE](NOTICE)
says what it is built with and under which licences those are.
