# Trying out dovecot-s3box

A whole mail system with s3box on your machine:

```
  webmail (Roundcube) ──► load balancer (HAProxy) ──► Dovecot 1   Dovecot 2    + s3box-notify each
  MX, submission (Postfix) ──── LMTP ───────────────►     │           │
                                                          ├── PostgreSQL: the mail state
                                                          └── SeaweedFS (S3): the messages
```

```
docker compose up -d
```

The first start pulls the images and builds the Postfix one; a minute
later everything is up.

| what | where |
|---|---|
| webmail | <http://127.0.0.1:8080> |
| IMAP through the load balancer | `127.0.0.1:1143` |
| IMAP on host 1 / host 2 directly | `127.0.0.1:1144` / `127.0.0.1:1145` |
| submission (send mail, login required) | `127.0.0.1:1587` |
| MX (receive mail, SMTP) | `127.0.0.1:2525` |
| users | `alice@example.test` / `alice`, `bob@example.test` / `bob` |

## Things to try

**Send and read mail.** Log in to the webmail as Alice, write to
`bob@example.test`, log in as Bob in a private window. Or from the shell:

```
curl -s smtp://127.0.0.1:1587 -u alice@example.test:alice \
  --mail-from alice@example.test --mail-rcpt bob@example.test \
  -T - <<<$'Subject: hello\r\n\r\nstored once in S3\r\n'
curl -s -u bob@example.test:bob 'imap://127.0.0.1:1144/INBOX;UID=1'   # on host 1
curl -s -u bob@example.test:bob 'imap://127.0.0.1:1145/INBOX;UID=1'   # the same on host 2
```

**Two hosts, one mailbox.** Point a mail client at `1144` and another at
`1145` with the same user. Flag, move or delete on one and watch the other;
a client in IDLE on one host hears of a new mail delivered through the
other within a second.

**Take a host away.** `docker compose rm -sf dovecot1 && docker compose up
-d dovecot1` – the host comes back with nothing on it and rebuilds what it
needs from the database. The webmail goes on through the other host
meanwhile.

**Look inside.**

```
docker compose exec postgres psql -U postgres s3box -c 'select uid, flags, expunged from messages'
docker compose exec s3 sh -c "echo 'fs.ls /buckets/mail/m' | weed shell"
```

**Clean up** what s3box leaves on purpose, as cron would every night:
`docker compose run --rm janitor`.

## Stopping

`docker compose down` stops it, `docker compose down -v` also removes all
mail.

## For trying out only

No TLS, plain-text passwords, demo keys in this directory, mail to other
domains is refused, and every port listens on 127.0.0.1 only. For a real
setup see [docs/setup.md](../../docs/setup.md); the files here are a
template for it:

| file | what |
|---|---|
| `compose.yaml` | the services and how they start |
| `dovecot.conf` | Dovecot with s3box, the same on both hosts |
| `users` | the users (a passwd-file) |
| `mx/start.sh` | Postfix: MX, submission, LMTP to Dovecot |
| `haproxy.cfg` | the load balancer |
| `s3.json` | the S3 key SeaweedFS accepts |
| `notify-secret` | what s3box-notify signs its datagrams with |
