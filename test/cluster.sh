#!/bin/sh
# s3box on a CockroachDB cluster of three that loses a node: two Dovecot
# hosts, each with all three nodes in its s3box_db (libpq tries them in
# order), saving and changing while the node they are connected to is
# killed. Nothing may be lost or saved twice, and both hosts go on.
#
#   sh test/cluster.sh
#
# Docker, the cockroach image of the dms3-crdb container, and S3 as for
# test/s3box.sh (DMS3_*). Ports 26271-26273; the containers and their
# network are removed at the end.
set -u

here=$(cd "$(dirname "$0")" && pwd)
top=$(dirname "$here")
DOVECOT=${DOVECOT:-$top/.deps/dovecot}
DMS3_URL=${DMS3_URL:-http://127.0.0.1:9000}
DMS3_BUCKET=${DMS3_BUCKET:-mail}
DMS3_KEY=${DMS3_KEY:-dms3test}
DMS3_SECRET=${DMS3_SECRET:-dms3test-secret}
IMAGE=${CRDB_IMAGE:-$(docker inspect dms3-crdb --format '{{.Config.Image}}' \
  2>/dev/null || echo cockroachdb/cockroach:v24.2.4)}

root=$(mktemp -d "${TMPDIR:-/tmp}/s3box-cluster.XXXXXX")
net=s3box-cluster-$$
user="s3box-cluster-$$"
prefix="s3box-cluster-$$/"

cleanup() {
  for n in 1 2 3; do docker rm -f "$net-$n" > /dev/null 2>&1; done
  docker network rm "$net" > /dev/null 2>&1
  [ -n "${DMS3_KEEP:-}" ] || rm -rf "$root"
}
trap cleanup EXIT

failed=0
pass() { printf 'ok   %s\n' "$1"; }
fail() { printf 'FAIL %s\n' "$1"; failed=$((failed + 1)); }
expect() { # name expected actual
  if [ "$2" = "$3" ]; then pass "$1"; else
    fail "$1"; printf '     wanted: %s\n     got:    %s\n' "$2" "$3"; fi
}

# ----------------------------------------------------------------- cluster

docker network create "$net" > /dev/null
for n in 1 2 3; do
  docker run -d --name "$net-$n" --hostname "$net-$n" --network "$net" \
    -p "2627$n:26257" "$IMAGE" start --insecure \
    --join="$net-1,$net-2,$net-3" --advertise-addr="$net-$n" \
    --cache=64MiB --max-sql-memory=128MiB > /dev/null
done
docker exec "$net-1" ./cockroach init --insecure > /dev/null 2>&1
crdb() { # node sql
  docker exec "$net-$1" ./cockroach sql --insecure --format=tsv -e "$2" \
    2>/dev/null | sed 1d
}
for _ in $(seq 60); do
  [ "$(crdb 1 'select count(*) from crdb_internal.gossip_liveness')" = 3 ] &&
    break
  sleep 1
done
crdb 1 "create database s3box;
        set cluster setting kv.rangefeed.enabled = true;
        -- a dead node is noticed after this, its ranges moved on
        set cluster setting server.time_until_store_dead = '1m15s'" \
  > /dev/null
(cd "$top/db" && S3BOX_DB_PORT=26271 "$top/build/s3box-migrate" up) \
  > "$root/migrate.out" 2>&1 &&
  pass "three nodes, the schema on them" ||
  { fail "three nodes, the schema on them"; cat "$root/migrate.out"; exit 1; }

# -------------------------------------------------------------------- hosts

# a starts with node 1, b with node 2: each its own way round the cluster
for host in a b; do
  case $host in
    a) ports=26271,26272,26273 ;;
    b) ports=26272,26273,26271 ;;
  esac
  mkdir -p "$root/$host/run" "$root/$host/state"
  cat > "$root/$host.conf" <<EOF
dovecot_config_version = 2.4.0
dovecot_storage_version = 2.4.0
base_dir = $root/$host/run
state_dir = $root/$host/state
log_path = $root/$host/dovecot.log
default_internal_user = $(id -un)
default_internal_group = $(id -gn)
default_login_user = $(id -un)
mail_uid = $(id -u)
mail_gid = $(id -g)

mail_plugins {
  s3box = yes
}
mail_driver = s3box
mail_path = $root/$host/mail
s3box_db = host=127.0.0.1,127.0.0.1,127.0.0.1 port=$ports user=root dbname=s3box sslmode=disable connect_timeout=3

s3box {
  fs s3 {
    fs_s3_url = $DMS3_URL
    fs_s3_bucket = $DMS3_BUCKET
    fs_s3_access_key = $DMS3_KEY
    fs_s3_secret_key = $DMS3_SECRET
    fs_s3_prefix = $prefix
  }
}
EOF
done

on() { # host "command [subcommand]" args...
  host=$1
  cmd=$2
  shift 2
  # shellcheck disable=SC2086
  USER=$user HOME="$root/$host" "$DOVECOT/bin/doveadm" -c "$root/$host.conf" \
    $cmd --no-userdb-lookup "$@"
}
message() { # subject
  printf 'From: a@example.com\nTo: b@example.com\nSubject: %s\n\nbody of %s\n' \
    "$1" "$1"
}
uids() { # host
  on "$1" search mailbox INBOX all | awk '{print $2}' | xargs
}

# a fresh cluster holds new ranges on two nodes for a while: one down then
# is a lost quorum, which no client can do anything about. Three copies of
# everything first.
for _ in $(seq 180); do
  [ "$(crdb 1 "select count(*) from crdb_internal.ranges_no_leases
               where array_length(replicas, 1) < 3")" = 0 ] && break
  sleep 1
done
expect "every range on all three nodes" 0 \
  "$(crdb 1 "select count(*) from crdb_internal.ranges_no_leases
             where array_length(replicas, 1) < 3")"

for i in $(seq 10); do message "before $i" | on a save -m INBOX; done
on b "flags add" '\Seen' mailbox INBOX uid 1:5
expect "ten saved on a, five \\Seen on b, both agree" "10 5" \
  "$(on b "mailbox status" "messages unseen" INBOX |
     sed 's/.*messages=\([0-9]*\) unseen=\([0-9]*\).*/\1 \2/')"

# ------------------------------------------------------------ losing a node

message "from the session" | sed 's/$/\r/' > "$root/append.eml"

# b saves without pause, a session on a stays open on node 1 throughout
{
  i=0
  while [ ! -f "$root/stop" ]; do
    i=$((i + 1))
    if message "during $i" | on b save -m INBOX 2>> "$root/b.err"; then
      echo "during $i" >> "$root/saved"
    else
      echo "during $i" >> "$root/refused"
    fi
  done
} &
saver=$!

{
  printf 'a SELECT INBOX\r\n'
  sleep 3
  # node 1 dies under the session
  docker kill "$net-1" > /dev/null
  date +%s > "$root/killed"
  sleep 1
  printf 'b STORE 6:10 +FLAGS (\\Flagged)\r\n'
  sleep 1
  printf 'c APPEND INBOX {%d}\r\n' "$(wc -c < "$root/append.eml")"
  sleep 1
  cat "$root/append.eml"
  printf '\r\n'
  sleep 15
  printf 'd NOOP\r\n'
  sleep 1
  printf 'e LOGOUT\r\n'
} | USER=$user HOME="$root/a" "$DOVECOT/libexec/dovecot/imap" \
  -c "$root/a.conf" > "$root/session.out" 2>&1

touch "$root/stop"
wait "$saver"

tr -d '\r' < "$root/session.out" > "$root/session.txt"
expect "the session on a: STORE goes on after node 1 died" "b OK" \
  "$(grep '^b ' "$root/session.txt" | cut -c1-4)"
expect "and APPEND" "c OK" "$(grep '^c ' "$root/session.txt" | cut -c1-4)"

saved=$(cat "$root/saved" 2>/dev/null | wc -l | tr -d ' ')
refused=$(cat "$root/refused" 2>/dev/null | wc -l | tr -d ' ')
expect "b saved throughout, none refused ($saved saved)" 0 "${refused:-0}"
[ "${refused:-0}" = 0 ] || head -3 "$root/b.err"

# what was saved is there once, on both hosts and in the database
total=$((10 + ${saved:-0} + 1))
expect "every message once: $total on a" "$total" \
  "$(on a "mailbox status" messages INBOX | sed 's/.*=//')"
expect "and on b" "$total" "$(uids b | wc -w | tr -d ' ')"
expect "no subject twice" "" \
  "$(on a fetch hdr.subject mailbox INBOX all | sed -n 's/^hdr.subject: //p' |
     sort | uniq -d | head -3)"
expect "the session's \\Flagged on 6:10 is on b" 5 \
  "$(on b search mailbox INBOX flagged | wc -l | tr -d ' ')"
expect "every message reads" "" \
  "$(on b fetch text mailbox INBOX all > /dev/null 2> "$root/read.err";
     cat "$root/read.err")"

# ---------------------------------------------------------- node 1 is back

docker start "$net-1" > /dev/null
for _ in $(seq 60); do
  [ "$(crdb 1 'select count(*) from crdb_internal.gossip_liveness
               where draining = false')" = 3 ] && break
  sleep 1
done
message "after" | on a save -m INBOX
expect "node 1 back: a saves, b sees it" "$((total + 1))" \
  "$(uids b | wc -w | tr -d ' ')"
expect "node 1 has it all" "$((total + 1))" \
  "$(crdb 1 "select count(*) from s3box.messages m join s3box.mailboxes b
             on b.id = m.mailbox_id
             where b.user_name = '$user' and not m.expunged")"

on a "mailbox delete" INBOX > /dev/null 2>&1

for host in a b; do
  if grep -q "Panic\|Fatal" "$root/$host/dovecot.log" 2>/dev/null; then
    fail "log of $host is clean"
    grep "Panic\|Fatal" "$root/$host/dovecot.log" | head -5
  fi
done

echo
if [ $failed -eq 0 ]; then echo "all passed"; else echo "$failed failed"; fi
exit $failed
