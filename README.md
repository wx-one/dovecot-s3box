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
                                        ├──── PostgreSQL / CockroachDB ─  UIDs, flags, modseqs, expunges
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

## Quick start

A whole mail system on your machine – two Dovecot hosts on s3box,
PostgreSQL, SeaweedFS as the S3 store, a load balancer, Postfix as MX and
Roundcube as webmail:

```
git clone https://github.com/wx-one/dovecot-s3box
cd dovecot-s3box/deploy/compose
docker compose up -d
```

Open <http://127.0.0.1:8080> and log in as `alice@example.test` with the
password `alice`; send a mail to `bob@example.test` (password `bob`) and
read it in another browser. Or with any mail client: IMAP on
`127.0.0.1:1143` (the load balancer), `1144` and `1145` (each host
directly), submission on `1587`, the MX on `2525`. A mail saved on one host
is there on the other at once – nothing is kept on either.

[deploy/compose/README.md](deploy/compose/README.md) has more to try, such
as taking a host away. `docker compose down -v` removes it all again. It is
for trying out only: no TLS, demo passwords.

## Setting it up

The pieces, each a step in **[docs/setup.md](docs/setup.md)**:

1. **A database** – PostgreSQL or CockroachDB – with a user for the
   migrations and one for Dovecot.
2. **A bucket** in any S3 store, and a key for it.
3. **The schema**: `s3box-migrate up`.
4. **Dovecot 2.4 with s3box** – the image `ghcr.io/wx-one/dovecot-s3box`
   (amd64 and arm64),
   or the plugins built for your Dovecot – with the same configuration on
   every host.
5. **s3box-notify** beside every Dovecot, so IDLE hears of other hosts'
   changes at once.
6. **A load balancer** for IMAP: any TCP one.
7. **Your MX** delivering by LMTP to any host.
8. **s3box-janitor** once a day from cron.

On Kubernetes, [`deploy/kubernetes.yaml`](deploy/kubernetes.yaml) is all of
that but the database, the bucket and the MX.

Only want attachments in S3 on an existing server? `fs-s3` alone does that
with sdbox or mdbox: [docs/configuration.md](docs/configuration.md#fs-s3-the-lib-fs-driver).

## What it does

- **Any host, any user, at the same time**: IMAP sessions and deliveries on
  different hosts see each other's changes as if on one machine – flags,
  expunges, new mailboxes, subscriptions.
- **Nothing on the hosts that matters**: the local index is a cache, rebuilt
  from the database when lost; big ones start from a snapshot in S3.
- **Messages written once**: copy and move make a new row, not a new
  object; an object goes when the last row pointing at it does.
- **The same UIDs and modseqs on every host**, so CONDSTORE and QRESYNC
  clients can switch hosts freely.
- **IDLE pushed across hosts** within milliseconds, with s3box-notify.
- **ACLs, shared folders and IMAP METADATA** in the database, valid on every
  host at once; `quota_driver = count` holds across hosts.
- **Moving users over with dsync**, keeping UIDs, so clients keep their
  caches.
- **Metrics** for every database transaction, for Prometheus.

## Limits

- Without s3box-notify, IDLE learns of another host's changes by asking
  every 5 seconds.
- Saves into one mailbox are serial: about 11 a second into one mailbox on a laptop, while different mailboxes do not wait on each other ([design.md](docs/design.md#how-far-it-goes)).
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

## Documentation

| | |
|---|---|
| [docs/setup.md](docs/setup.md) | setting it up, step by step |
| [docs/configuration.md](docs/configuration.md) | every setting and command |
| [docs/operations.md](docs/operations.md) | upgrades, moving users, many logins, failures, backups, Kubernetes |
| [docs/design.md](docs/design.md) | how it works inside, and how far it goes |
| [deploy/compose](deploy/compose) | the whole system on one machine, to try out |
| [deploy/kubernetes.yaml](deploy/kubernetes.yaml) | the hosts on Kubernetes |
| [CHANGELOG.md](CHANGELOG.md) | what changed in each version |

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
