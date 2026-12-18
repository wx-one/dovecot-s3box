#!/bin/sh
# Load on s3box: IMAP sessions on two hosts appending as fast as they can,
# then flags on all of it, then checked that every message is there once.
#
#   sh test/load.sh                 8 sessions x 200 messages, one mailbox
#   LOAD_SESSIONS=16 LOAD_MESSAGES=500 LOAD_SPREAD=1 sh test/load.sh
#
#   LOAD_SESSIONS   concurrent IMAP sessions, half on each host     (8)
#   LOAD_MESSAGES   messages each session appends                   (200)
#   LOAD_SPREAD     1: a user of its own per session; otherwise all
#                   append to one INBOX, the hardest case: every save
#                   is a transaction on the same mailbox row          (0)
#   LOAD_SIZE       bytes of body per message                        (2000)
#
# Same environment as test/s3box.sh. Every session pipelines its APPENDs
# (LITERAL+), so what is measured is s3box, not the client's round trips.
set -u

here=$(cd "$(dirname "$0")" && pwd)
top=$(dirname "$here")
DOVECOT=${DOVECOT:-$top/.deps/dovecot}
S3BOX_DB=${S3BOX_DB:-host=127.0.0.1 port=26260 user=root dbname=s3box sslmode=disable}
DMS3_URL=${DMS3_URL:-http://127.0.0.1:9000}
DMS3_BUCKET=${DMS3_BUCKET:-mail}
DMS3_KEY=${DMS3_KEY:-dms3test}
DMS3_SECRET=${DMS3_SECRET:-dms3test-secret}
SESSIONS=${LOAD_SESSIONS:-8}
MESSAGES=${LOAD_MESSAGES:-200}
SPREAD=${LOAD_SPREAD:-0}
SIZE=${LOAD_SIZE:-2000}

root=$(mktemp -d "${TMPDIR:-/tmp}/s3box-load.XXXXXX")
[ -n "${DMS3_KEEP:-}" ] || trap 'rm -rf "$root"' EXIT
prefix="s3box-load-$$/"

failed=0
pass() { printf 'ok   %s\n' "$1"; }
fail() { printf 'FAIL %s\n' "$1"; failed=$((failed + 1)); }
expect() { # name expected actual
  if [ "$2" = "$3" ]; then pass "$1"; else
    fail "$1"; printf '     wanted: %s\n     got:    %s\n' "$2" "$3"; fi
}

for host in a b; do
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
mail_path = $root/$host/mail/%{user}
s3box_db = $S3BOX_DB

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

user_of() { # session
  if [ "$SPREAD" = 1 ]; then echo "s3box-load-$$-$1"; else echo "s3box-load-$$"; fi
}
host_of() { # session
  [ $(($1 % 2)) = 0 ] && echo a || echo b
}
imap() { # host user < commands
  USER=$2 HOME="$root/$1" "$DOVECOT/libexec/dovecot/imap" -c "$root/$1.conf"
}
doveadm() { # host user "command [subcommand]" args...
  host=$1
  who=$2
  cmd=$3
  shift 3
  # shellcheck disable=SC2086
  USER=$who HOME="$root/$host" "$DOVECOT/bin/doveadm" -c "$root/$host.conf" \
    $cmd --no-userdb-lookup "$@"
}

# the sessions' input, written before the clock starts
body=$(head -c "$SIZE" /dev/zero | tr '\0' 'x' | fold -w 76)
for s in $(seq "$SESSIONS"); do
  {
    for i in $(seq "$MESSAGES"); do
      m=$(printf 'From: load@example.com\r\nSubject: load %s %s\r\n\r\n%s\r\n' \
            "$s" "$i" "$(printf '%s' "$body" | sed 's/$/\r/')")
      printf 'a%s APPEND INBOX {%d+}\r\n%s\r\n' "$i" "${#m}" "$m"
    done
    printf 'z LOGOUT\r\n'
  } > "$root/in.$s"
done
# one session first, so the mailbox exists when the others race
for s in $(seq "$SESSIONS"); do
  doveadm "$(host_of "$s")" "$(user_of "$s")" "mailbox status" messages INBOX \
    > /dev/null 2>&1
done

printf 'load: %s sessions x %s messages of %s bytes, %s\n' "$SESSIONS" \
  "$MESSAGES" "$SIZE" "$([ "$SPREAD" = 1 ] && echo "a user each" ||
                         echo "all into one INBOX")"

start=$(date +%s%N)
for s in $(seq "$SESSIONS"); do
  # a pipe: Dovecot waits on its input with epoll, which a file refuses
  cat "$root/in.$s" | imap "$(host_of "$s")" "$(user_of "$s")" \
    > "$root/out.$s" 2>&1 &
done
wait
ms=$((($(date +%s%N) - start) / 1000000))

total=$((SESSIONS * MESSAGES))
ok=$(cat "$root"/out.* | tr -d '\r' | grep -c '^a[0-9]* OK')
printf 'load: %s appends in %d.%03ds: %s messages/s\n' "$ok" \
  $((ms / 1000)) $((ms % 1000)) $((ok * 1000 / (ms > 0 ? ms : 1)))
expect "every APPEND answered OK" "$total" "$ok"
[ "$ok" = "$total" ] &&
  : || cat "$root"/out.* | tr -d '\r' | grep '^a[0-9]* \(NO\|BAD\)' | head -3

# every message once, on both hosts
if [ "$SPREAD" = 1 ]; then
  seen=0
  for s in $(seq "$SESSIONS"); do
    n=$(doveadm a "$(user_of "$s")" search mailbox INBOX all | wc -l)
    seen=$((seen + n))
  done
  expect "all $total there" "$total" "$seen"
else
  who=$(user_of 1)
  expect "all $total in the one INBOX, seen from a" "$total" \
    "$(doveadm a "$who" search mailbox INBOX all | wc -l | tr -d ' ')"
  expect "and from b" "$total" \
    "$(doveadm b "$who" search mailbox INBOX all | wc -l | tr -d ' ')"
  expect "each uid once, none missing" "1 $total $total" \
    "$(doveadm b "$who" search mailbox INBOX all | awk '{print $2}' |
       sort -n | uniq | awk 'NR == 1 {f = $1} {l = $1; n++}
                             END {print f, l, n}')"

  start=$(date +%s%N)
  doveadm a "$who" "flags add" '\Seen' mailbox INBOX all
  ms=$((($(date +%s%N) - start) / 1000000))
  printf 'load: \\Seen on all %s on a in %d.%03ds\n' "$total" \
    $((ms / 1000)) $((ms % 1000))
  expect "and b has none unseen" 0 \
    "$(doveadm b "$who" "mailbox status" unseen INBOX | sed 's/.*=//')"
fi

for s in $(seq "$SESSIONS"); do
  doveadm a "$(user_of "$s")" "mailbox delete" INBOX > /dev/null 2>&1
done

for host in a b; do
  if grep -q "Panic\|Fatal" "$root/$host/dovecot.log" 2>/dev/null; then
    fail "log of $host is clean"
    grep "Panic\|Fatal" "$root/$host/dovecot.log" | head -5
  fi
done

echo
if [ $failed -eq 0 ]; then echo "all passed"; else echo "$failed failed"; fi
exit $failed
