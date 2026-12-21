# Running dovecot-s3box

What comes after [setup.md](setup.md): upgrades, moving users over, many
logins, losing parts of the system, backups, Kubernetes.

- [Upgrading](#upgrading)
- [Moving users onto s3box](#moving-users-onto-s3box)
- [Many logins](#many-logins)
- [When something fails](#when-something-fails)
- [Backups](#backups)
- [Running it on Kubernetes](#running-it-on-kubernetes)

## Upgrading

1. Read the [CHANGELOG](../CHANGELOG.md) of the new version.
2. Run `s3box-migrate up` of the new version against the database, then
   grant new tables to the Dovecot user, if there are any
   ([setup.md](setup.md#1-the-database)). The new hosts expect the schema
   they come with, so this goes first.
3. Replace the hosts one after another. A host taken away loses nothing:
   its clients reconnect through the load balancer to another one.

On Kubernetes the init container does step 2 and a rolling update step 3.
A plugin is only loaded by the Dovecot version it was built for: when you
build it yourself, build it again for every new Dovecot.

## Moving users onto s3box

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

## Many logins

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

## When something fails

- **A Dovecot host, or its disk**: nothing is lost – everything is in the
  database and S3. Its clients reconnect to another host; a new host
  rebuilds the indexes it needs from the database, big ones from their
  snapshot in S3.
- **A CockroachDB node**: the hosts connected to it reconnect to another
  (list several in `s3box_db`); a transaction whose COMMIT got no answer is
  checked before it is retried, so nothing is saved twice.
- **The PostgreSQL primary**: mail stops until it is back or a replica took
  over; point `s3box_db` at an address that follows the primary.
- **S3**: saves and reads of message bodies fail until it is back; flags,
  listings and everything else in the database go on.
- **s3box-notify**: IDLE falls back to asking the database every 60
  seconds; nothing else depends on it.
- **The janitor**: nothing urgent – what it removes only takes up space.

## Backups

The database and the bucket together are the mail: rows without objects
have no message bodies, objects without rows are not mailboxes. Back up
both, the database first and the bucket after it: an object is written
before the row that points at it, so the bucket then has every object the
rows in the backup need – except those of messages expunged between the
two backups. The local indexes need no backup.

## Running it on Kubernetes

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
