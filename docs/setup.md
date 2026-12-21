# Setting up dovecot-s3box

This guide takes you from nothing to a mail system on s3box: a database, a
bucket, any number of Dovecot hosts, an MX delivering to them and a load
balancer in front. To see it all running first, start the example in
[`deploy/compose`](../deploy/compose) – it is the same system on one
machine, and its files are a good template for yours.

Every setting named here is described in
[configuration.md](configuration.md); how to run the system once it is up
is in [operations.md](operations.md).

- [What you need](#what-you-need)
- [1. The database](#1-the-database)
- [2. The bucket](#2-the-bucket)
- [3. The schema](#3-the-schema)
- [4. Dovecot](#4-dovecot)
- [5. s3box-notify](#5-s3box-notify)
- [6. The load balancer](#6-the-load-balancer)
- [7. The MX](#7-the-mx)
- [8. The janitor](#8-the-janitor)
- [9. Checking it](#9-checking-it)

## What you need

```
  clients ──► load balancer ──► Dovecot + s3box-notify   (as many as you like, all alike)
  MX ──── LMTP ──────────────►        │
                                       ├── PostgreSQL or CockroachDB   the mail state
                                       └── S3                          the messages
  cron ──► s3box-janitor
```

- **Dovecot 2.4** with the s3box plugins. The image
  `ghcr.io/wx-one/dovecot-s3box` has Dovecot 2.4.5 with everything in it.
  To load the plugins into a Dovecot of your own, build them against that
  Dovecot (see [Building](../README.md#building)): a plugin is only loaded
  by the Dovecot version it was built for.
- **A database**: PostgreSQL (the CI runs on 17) or CockroachDB (24.2).
  PostgreSQL is the easier start; CockroachDB is the one to scale writes
  out on. [configuration.md](configuration.md#cockroachdb-or-postgresql)
  compares them.
- **An S3 store** that speaks SigV4, in path or virtual-host style: AWS S3,
  MinIO, SeaweedFS, Ceph RGW, Garage and the like. The CI runs against
  MinIO, the example against SeaweedFS.
- **An MTA** to receive mail and hand it over by LMTP – Postfix below.
- **A TCP load balancer** for IMAP and LMTP, or DNS with several addresses.

No host needs a disk that matters: each keeps only a cache it can rebuild.

## 1. The database

Create a database and two users: one that may change the schema, for the
migrations, and one that may only read and write rows, for Dovecot,
s3box-notify and the janitor.

PostgreSQL:

```sql
CREATE DATABASE s3box;
CREATE USER s3box_migrate PASSWORD '...';
CREATE USER s3box PASSWORD '...';
ALTER DATABASE s3box OWNER TO s3box_migrate;
\c s3box
ALTER SCHEMA public OWNER TO s3box_migrate;
-- after step 3, and again after a migration that adds a table:
GRANT SELECT, INSERT, UPDATE, DELETE ON ALL TABLES IN SCHEMA public TO s3box;
```

CockroachDB:

```sql
CREATE DATABASE s3box;
CREATE USER s3box_migrate WITH PASSWORD '...';
CREATE USER s3box WITH PASSWORD '...';
GRANT ALL ON DATABASE s3box TO s3box_migrate;
-- after step 3, and again after a migration that adds a table:
GRANT SELECT, INSERT, UPDATE, DELETE ON TABLE s3box.public.* TO s3box;
```

Every transaction s3box runs is serializable on both, and short. Keep the
database close to the Dovecot hosts: every sync and every save waits for
it at least once.

## 2. The bucket

Create one private bucket (here `mail`) and a key for it that may read,
write, delete and list objects in it – for AWS, `s3:GetObject`,
`s3:PutObject`, `s3:DeleteObject` and `s3:ListBucket` on the bucket and its
objects. Nothing needs to be public.

Objects are written once and never changed: messages under `m/`, index
snapshots of big mailboxes under `i/`. Versioning is not needed; if the
bucket has it, give it a lifecycle rule that removes old versions, or every
deleted message stays paid for.

Several systems can share a bucket with `fs_s3_prefix`.

## 3. The schema

`s3box-migrate` creates the tables and, on later versions, changes them.
It is in the image and in `build/` when you build yourself:

```
docker run --rm \
  -e DATABASE_URL='postgresql://s3box_migrate:...@db.example.com:5432/s3box?sslmode=verify-full' \
  ghcr.io/wx-one/dovecot-s3box:0.1.3 s3box-migrate up
```

For CockroachDB the URL is the same with its host and port (26257). Run it
before a new version of the plugin goes out; `s3box-migrate status` says
what is pending. Any number may run at once: one migrates, the others wait
and find nothing to do. Then grant the tables to the Dovecot user (step 1).

## 4. Dovecot

A whole `dovecot.conf` for one host – every host gets the same. It is the
one from [`deploy/kubernetes.yaml`](../deploy/kubernetes.yaml), with the
secrets in place:

```
dovecot_config_version = 2.4.0
dovecot_storage_version = 2.4.0

protocols = imap lmtp
mail_uid = vmail
mail_gid = vmail
first_valid_uid = 5000

ssl = required
ssl_server_cert_file = /etc/dovecot/tls/fullchain.pem
ssl_server_key_file = /etc/dovecot/tls/privkey.pem

# who your users are: a passwd-file here, LDAP or SQL work as well
passdb passwd-file {
  passwd_file_path = /etc/dovecot/users
}
userdb passwd-file {
  passwd_file_path = /etc/dovecot/users
  fields {
    uid = vmail
    gid = vmail
    home = /var/lib/s3box/%{user}
  }
}

# s3box: the messages in S3, everything else in the database
mail_plugins {
  s3box = yes
}
mail_driver = s3box
mail_path = %{home}/index            # a cache: may be lost any time
s3box_db = host=db.example.com port=5432 dbname=s3box user=s3box password=... sslmode=verify-full
s3box_notify_dir = /run/s3box-notify # with s3box-notify running (step 5)

s3box {
  fs s3 {
    fs_s3_url = https://s3.example.com
    fs_s3_bucket = mail
    fs_s3_region = eu-central-1
    fs_s3_access_key = ...
    fs_s3_secret_key = ...
  }
}

# IMAP METADATA in the database too
mail_attribute {
  dict s3box {
  }
}

namespace inbox {
  inbox = yes
  separator = /
  mailbox Drafts {
    special_use = \Drafts
    auto = subscribe
  }
  mailbox Sent {
    special_use = \Sent
    auto = subscribe
  }
  mailbox Trash {
    special_use = \Trash
    auto = subscribe
  }
  mailbox Junk {
    special_use = \Junk
    auto = subscribe
  }
}

service imap-login {
  inet_listener imap {
    port = 143
  }
  inet_listener imaps {
    port = 993
    ssl = yes
  }
}
service lmtp {
  inet_listener lmtp {
    port = 24
  }
  restart_request_count = 1000
}
# a process serves one connection after another and keeps its connections
# to the database and S3 (see operations.md, Many logins)
service imap {
  restart_request_count = 1000
}
```

What to look at:

- `home` and `mail_path` are on the host's own disk and only a cache: an
  `emptyDir` in Kubernetes, any local directory elsewhere. Losing it costs
  a rebuild from the database, nothing else.
- `s3box_db` is a libpq connection string; for a CockroachDB cluster list
  several hosts (`host=a,b,c`).
- Keep the secrets out of the main file if you like: `!include` a file
  only root can read, as `deploy/kubernetes.yaml` does.
- Shared folders, ACLs and quota need a few lines more:
  [configuration.md](configuration.md#acls-shared-folders-metadata).

With the image, the configuration comes from outside – mount it at
`/etc/dovecot`:

```
docker run -d --name dovecot \
  -v /srv/dovecot:/etc/dovecot:ro -v s3box-notify:/run/s3box-notify \
  -p 143:143 -p 993:993 -p 24:24 \
  ghcr.io/wx-one/dovecot-s3box:0.1.3
```

## 5. s3box-notify

Without it, a client in IDLE learns of a change made on another host within
5 seconds. With it, within milliseconds: one `s3box-notify` per host, beside
Dovecot, sharing `s3box_notify_dir` with it and telling the others by UDP.

```
S3BOX_DB='host=db.example.com dbname=s3box user=s3box password=... sslmode=verify-full' \
  s3box-notify --dir /run/s3box-notify --port 24250 \
    --peers mail1.internal,mail2.internal,mail3.internal \
    --secret-file /etc/s3box/notify-secret
```

- Run it as the user of the mail processes (`vmail`, uid 5000 in the
  image): they make the files it writes to.
- `--peers` are names, resolved every 30 seconds; a name with several
  addresses (a headless Service in Kubernetes, a DNS round robin) counts
  as all of them. Listing the host itself does no harm.
- The secret is any random string, the same on every host
  (`openssl rand -hex 32`). UDP port 24250 has to be open between the hosts.
- `S3BOX_DB` lets it ask the database every 10 seconds for what a lost
  datagram did not tell.

## 6. The load balancer

Any host serves any user, so a plain TCP load balancer will do – no
director, no proxy that knows users. HAProxy:

```
defaults
  mode tcp
  timeout connect 5s
  timeout client 30m
  timeout server 30m

frontend imaps
  bind :993
  default_backend imaps
backend imaps
  balance leastconn
  server mail1 10.0.0.11:993 check
  server mail2 10.0.0.12:993 check
  server mail3 10.0.0.13:993 check
```

The same for 143, and for LMTP on 24 if your MX should not pick a host
itself. Long timeouts keep IDLE connections open. To see the clients'
addresses in Dovecot's log, use the PROXY protocol (`send-proxy-v2` in
HAProxy, `haproxy = yes` on the listener and `haproxy_trusted_networks` in
Dovecot).

## 7. The MX

The MX receives mail and hands it to any Dovecot host by LMTP. Postfix, with
the users' domain as a virtual mailbox domain:

```
# main.cf
virtual_mailbox_domains = example.com
virtual_transport = lmtp:inet:lmtp.internal:24     # the load balancer, or a
                                                    # name with every host's address
# only accept mail for users that exist
smtpd_recipient_restrictions = permit_mynetworks, reject_unauth_destination,
                               reject_unverified_recipient
```

Postfix tries the next address of a name when one does not answer, so a
host down costs nothing. For submission (port 587, mail from your users),
Postfix can ask Dovecot whether a login is right:

```
# dovecot.conf
service auth {
  inet_listener auth-client {
    port = 12345                                    # reachable for the MTA only
  }
}

# main.cf
smtpd_sasl_type = dovecot
smtpd_sasl_path = inet:mail1.internal:12345
```

`deploy/compose/mx/start.sh` has a complete Postfix configuration of both.
Spam and virus filtering, DKIM and the rest sit in front of LMTP as they do
with any Dovecot.

## 8. The janitor

Some things s3box leaves on purpose: expunged messages stay as rows so hosts
that sync later learn of them, and an upload whose commit never came stays
in the bucket. `s3box-janitor` removes them. Run it once a day, on one
machine:

```
17 3 * * *  docker run --rm --env-file /etc/s3box/janitor.env ghcr.io/wx-one/dovecot-s3box:0.1.3 s3box-janitor
```

with `/etc/s3box/janitor.env`:

```
S3BOX_DB=host=db.example.com dbname=s3box user=s3box password=... sslmode=verify-full
S3BOX_S3_URL=https://s3.example.com
S3BOX_S3_BUCKET=mail
S3BOX_S3_REGION=eu-central-1
S3BOX_S3_ACCESS_KEY=...
S3BOX_S3_SECRET_KEY=...
```

`--dry-run` says what it would remove. Its options are in
[configuration.md](configuration.md#s3box-janitor).

## 9. Checking it

On any host:

```
doveadm user alice@example.com                     # the userdb finds her
doveadm mailbox list -u alice@example.com          # the database is reachable
printf 'Subject: test\n\nhello\n' | doveadm save -u alice@example.com
doveadm fetch -u alice@example.com 'hdr.subject' mailbox INBOX all
```

Then the same `fetch` on another host: it shows the message saved on the
first. Log in with a mail client through the load balancer, send yourself a
mail through the MX, and watch it arrive in IDLE.

If something fails, Dovecot's log says what: a database it cannot reach, an
S3 error with S3's own code, a user it cannot find. `log_debug =
event=s3box_db_finished` adds every database transaction with its duration.

From here: [operations.md](operations.md) for upgrades, moving users over,
many logins and backups; [`deploy/kubernetes.yaml`](../deploy/kubernetes.yaml)
for all of the above on Kubernetes.
