# Configuration reference

Every setting and every command of dovecot-s3box. For a guided setup start
with [setup.md](setup.md); for how it works inside, [design.md](design.md).

- [fs-s3: the lib-fs driver](#fs-s3-the-lib-fs-driver)
- [s3box: the mail storage](#s3box-the-mail-storage)
- [CockroachDB or PostgreSQL](#cockroachdb-or-postgresql)
- [ACLs, shared folders, METADATA](#acls-shared-folders-metadata)
- [Quota](#quota)
- [Metrics](#metrics)
- [s3box-notify](#s3box-notify)
- [s3box-janitor](#s3box-janitor)
- [s3box-migrate](#s3box-migrate)

## fs-s3: the lib-fs driver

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

What each lib-fs call is in S3, and how the driver runs inside Dovecot, is
in [design.md](design.md#fs-s3-how-it-runs).

## s3box: the mail storage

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

| setting | default | |
|---|---|---|
| `s3box_db` | – | libpq connection string of the database (required) |
| `s3box_notify_dir` | – | the directory shared with `s3box-notify`; empty: IDLE polls every 5 seconds |
| `s3box_index_snapshot` | `50000` | a rebuilt index of at least this many messages is left in S3 for the next host; `0` off |
| `fs_s3_*` in `s3box { fs s3 { } }` | | where the messages are, as for [fs-s3](#fs-s3-the-lib-fs-driver) |

## CockroachDB or PostgreSQL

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
  s3box is built and measured against (see [How far it goes](design.md#how-far-it-goes)).

## ACLs, shared folders, METADATA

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

## Quota

`quota_driver = count` counts from the index, which every host fills from
the same rows: a limit holds across hosts.

## Metrics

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

## s3box-notify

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

## s3box-janitor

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

## s3box-migrate

`build/s3box-migrate` holds the migrations (meta-db-migrate, `db/`):

```
cd db && ../build/s3box-migrate up       # db/database.json, or DATABASE_URL
```

The image has it as well, for CockroachDB and PostgreSQL alike:

```
docker run --rm -e DATABASE_URL='postgresql://root@crdb:26257/s3box?sslmode=verify-full' \
  ghcr.io/wx-one/dovecot-s3box:0.1.5 s3box-migrate up
docker run --rm -e DATABASE_URL='postgresql://s3box@pg:5432/s3box?sslmode=verify-full' \
  ghcr.io/wx-one/dovecot-s3box:0.1.5 s3box-migrate up
```

Run it before a new version of the plugin goes out; `s3box-migrate status`
says what is pending. Any number may run at once: one takes the database's
migration lock and migrates, the others wait and then find nothing to do.
On Kubernetes every pod does it before Dovecot starts ([operations.md](operations.md#running-it-on-kubernetes)).
