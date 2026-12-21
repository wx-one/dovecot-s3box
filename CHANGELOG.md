# Changelog

## 0.1.5

### Changes

- arm64: the image `ghcr.io/wx-one/dovecot-s3box` is one image for amd64 and arm64, and every
  release has a tarball for each. Both are built and tested natively, the test suites on
  CockroachDB and PostgreSQL included, on a runner of their own architecture.
- Built with metalang 946da7c (amd64 and arm64) and meta-db-migrate 0.8.1.
- `deploy/kubernetes.yaml`, `deploy/compose` and the documentation use the image of 0.1.5.

## 0.1.4

### Fixes

- STATUS of INBOX, or of a mailbox with `auto = create` or `subscribe`, before anything made it
  makes it, as opening it does, instead of answering that it does not exist. STATUS of a mailbox
  not open comes from the database, and that skipped the making: a client whose first command on
  a user's first login is STATUS INBOX - Roundcube - got "Mailbox doesn't exist".

### Documentation

- `deploy/compose`: a whole mail system to try out with one `docker compose up` - two Dovecot
  hosts on s3box behind a load balancer, PostgreSQL, SeaweedFS as the S3 store, Postfix as MX
  and for submission, Roundcube as webmail.
- A quick start in the README, and the documentation in `docs/`: a step-by-step setup
  (`setup.md`), every setting and command (`configuration.md`), upgrades, moving users,
  failures and backups (`operations.md`), and how it works inside (`design.md`).
- `deploy/kubernetes.yaml` and the examples use the image of 0.1.4.

## 0.1.3

### Changes

- Built with metalang 9466413. A query is released by the compiler at the end of the block that
  holds it, also one picked by a condition and one nested into another, instead of by a release
  written beside each of them; nothing changes in what the programs do.

## 0.1.2

### Fixes

- A sync no longer lifts the mailbox's modseqs in the database after every change. Any session's
  STORE leaves the index's own count past the database's until its sync, and every sync took that
  for an index rebuilt from scratch: it rewrote the modseq of every message of the mailbox - each
  flag change cost as much as the mailbox is large - and every other host then pulled all of them
  again. Now only after a rebuild or a snapshot.
- The janitor removes tombstones one mailbox per transaction. One statement for a batch of 2000 held
  the rows of hundreds of mailboxes - the rows every save and flag change writes - and under load
  it conflicted with all of them and never got through.
- Mail processes no longer leak every statement they run. Each query owns an allocation that was
  never given back; with processes serving many connections it added up.
- A login no longer closes the database connection and opens another when `s3box_db` has no
  `connect_timeout` of its own.
- The janitor removes tombstones over several connections at once (`--workers`, 8 by default):
  one after the other it did not keep up with a server expunging all day. 3.5 times as fast in
  a test of 40 000 tombstones.

### Deployment

- `deploy/kubernetes.yaml`: IMAP and LMTP processes serve up to 1000 connections each, keeping their
  connections to the database and S3, and the pods have the whole port range for them. The README
  says why (Many logins).

## 0.1.1

### Fixes

- Messages and mailboxes get guids of 128 random bits. Dovecot's own are made of the time, the
  process id and a hash of the hostname: Dovecot instances with the same hostname - containers
  with `--network host` or a fixed hostname on one machine, pods with `hostNetwork` on one node,
  cloned VMs - could make the same guid in the same microsecond, and one message overwrote the
  other's object in S3. The Kubernetes deployment of `deploy/`, where every pod has a hostname of
  its own, was not affected.
- Two sessions on one host that open a mailbox new to that host no longer both rebuild its index:
  the rebuild runs under the index's lock, and the second finds the index the first made. The
  reset of the second had replaced the transaction log under the first (SERVERBUG on a user's
  first login).
- Listing mailboxes no longer drops a user's INBOX that another session is creating that moment.

### Releases

- Every release now carries the release tarball (the Dovecot modules, s3box-notify, s3box-janitor,
  s3box-migrate, the licences) with its SHA-256, and CycloneDX 1.6 SBOMs of it and of the image;
  the image has an SBOM attestation besides its build provenance and cosign signature. The base
  image is pinned by digest.

## 0.1.0

The first release.

### s3box, a mail storage

- Messages are objects in S3, written once; mailboxes, UIDs, flags, keywords, modseqs and expunges are
  rows in CockroachDB or PostgreSQL, changed in serializable transactions. Dovecot's index on each host is a cache of
  those rows: any number of hosts serve the same mailbox at once, and losing a host or its disk loses
  nothing.
- Equal modseqs on every host, so CONDSTORE and QRESYNC work across hosts.
- Mailboxes, subscriptions, ACLs (`acl_driver = s3box`), METADATA and other dicts (`dict s3box`) and
  shared folders live in the database.
- STATUS of a mailbox that is not open, and deliveries (LMTP, LDA, APPEND), do not build an index.
- Index snapshots in S3: a host that built the index of a big mailbox leaves it for the next one.
- Saves keep the UIDs dsync asks for, so `doveadm backup` moves users over with their UIDs.
- Every database transaction is an event (`s3box_db_finished`) for Dovecot's metrics.
- Passes Dovecot's imaptest compliance suite (72 test groups) on one host; behind a load balancer
  over three hosts, all but `\Recent` across hosts, which is each host's.

### fs-s3, a lib-fs driver

- Everything Dovecot puts through lib-fs can live in S3, above all the attachments of sdbox and mdbox
  (`mail_ext_attachment`). Path-style and virtual-host addressing, AWS Signature V4.

### Programs

- `s3box-notify`: one per host; IDLE on one host hears of a change on another within milliseconds,
  over UDP between the hosts, with the database polled for what gets lost.
- `s3box-janitor`: old tombstones, orphaned rows and objects, index snapshots of mailboxes that are gone,
  and mailboxes past 2³¹ UIDs given new ones.
- `s3box-migrate`: the database schema.

### Deployment

- A Dockerfile for Dovecot 2.4.5 with all of the above, and Kubernetes manifests: identical Dovecot pods
  with s3box-notify beside each, the schema migrated by an init container (one pod at a time, by the
  database's migration lock), IMAP and LMTP services, the janitor as a CronJob.
