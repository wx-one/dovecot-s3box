# How dovecot-s3box works

The inside: how fs-s3 runs in Dovecot, where s3box keeps what, what each
IMAP operation does, and how far it goes. To set it up, see
[setup.md](setup.md).

## fs-s3: how it runs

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

## s3box: where things are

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
  milliseconds (see [s3box-notify](configuration.md#s3box-notify)); a session asks the database every 60 seconds
  besides. Without them it reads its mailbox's row every 5 seconds – one
  lookup by primary key.

How `s3box-notify` carries changes between hosts is in
[configuration.md](configuration.md#s3box-notify).

## How far it goes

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
