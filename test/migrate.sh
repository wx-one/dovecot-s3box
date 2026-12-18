#!/bin/sh
# Moving a user onto s3box with dsync: a Maildir with folders, flags and
# keywords, copied over by `doveadm backup -R`, then kept in step by running
# it again until the switch - the old server is the only one written to
# until then, so one way is the right way (a two-way `doveadm sync` without
# a state cannot tell a message expunged there from one new here). What the
# README's migration section describes, run.
#
#   sh test/migrate.sh
#
# Same environment as test/s3box.sh.
set -u

here=$(cd "$(dirname "$0")" && pwd)
top=$(dirname "$here")
DOVECOT=${DOVECOT:-$top/.deps/dovecot}
S3BOX_DB=${S3BOX_DB:-host=127.0.0.1 port=26260 user=root dbname=s3box sslmode=disable}
DMS3_URL=${DMS3_URL:-http://127.0.0.1:9000}
DMS3_BUCKET=${DMS3_BUCKET:-mail}
DMS3_KEY=${DMS3_KEY:-dms3test}
DMS3_SECRET=${DMS3_SECRET:-dms3test-secret}

root=$(mktemp -d "${TMPDIR:-/tmp}/s3box-migrate.XXXXXX")
[ -n "${DMS3_KEEP:-}" ] || trap 'rm -rf "$root"' EXIT
user="s3box-migrate-$$"
prefix="s3box-migrate-$$/"

failed=0
pass() { printf 'ok   %s\n' "$1"; }
fail() { printf 'FAIL %s\n' "$1"; failed=$((failed + 1)); }
expect() { # name expected actual
  if [ "$2" = "$3" ]; then pass "$1"; else
    fail "$1"; printf '     wanted: %s\n     got:    %s\n' "$2" "$3"; fi
}

common() { # name
  mkdir -p "$root/$1/run" "$root/$1/state"
  cat <<EOF
dovecot_config_version = 2.4.0
dovecot_storage_version = 2.4.0
base_dir = $root/$1/run
state_dir = $root/$1/state
log_path = $root/$1/dovecot.log
default_internal_user = $(id -un)
default_internal_group = $(id -gn)
default_login_user = $(id -un)
mail_uid = $(id -u)
mail_gid = $(id -g)

# dsync wants one separator on both sides: say it on the old server first
namespace inbox {
  inbox = yes
  separator = /
}
EOF
}

# the old server: Maildir
{
  common old
  cat <<EOF
mail_driver = maildir
mail_path = $root/old/Maildir
EOF
} > "$root/old.conf"

# the new one: s3box
{
  common new
  cat <<EOF
mail_plugins {
  s3box = yes
}
mail_driver = s3box
mail_path = $root/new/mail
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
} > "$root/new.conf"

on() { # old|new "command [subcommand]" args...
  side=$1
  cmd=$2
  shift 2
  # shellcheck disable=SC2086
  USER=$user HOME="$root/$side" "$DOVECOT/bin/doveadm" -c "$root/$side.conf" \
    $cmd --no-userdb-lookup "$@"
}
message() { # subject
  printf 'From: a@example.com\nTo: b@example.com\nSubject: %s\nMessage-ID: <%s@example.com>\n\nbody of %s\n' \
    "$1" "$(echo "$1" | tr ' ' '-')" "$1"
}
summary() { # side: every message as mailbox uid subject flags, sorted
  for box in $(on "$1" "mailbox list" | sort); do
    on "$1" fetch 'mailbox uid hdr.subject flags' mailbox "$box" all |
      awk -v box="$box" '
        /^mailbox: / { next }
        /^uid: / { uid = $2 }
        /^hdr.subject: / { sub(/^hdr.subject: /, ""); subj = $0 }
        /^flags: / { sub(/^flags: /, ""); gsub(/\\Recent ?/, "");
                     print box, uid, subj, "[" $0 "]" }'
  done
}

# --------------------------------------------------------------- the old

on old "mailbox create" Archive Archive/2025 Sent
for i in 1 2 3 4 5; do message "inbox $i" | on old save -m INBOX; done
for i in 1 2; do message "archived $i" | on old save -m Archive/2025; done
message "sent 1" | on old save -m Sent
on old "flags add" '\Seen' mailbox INBOX uid 1:3
on old "flags add" '\Flagged $Label1 Project' mailbox INBOX uid 2
on old "flags add" '\Answered \Seen' mailbox Sent all
on old expunge mailbox INBOX uid 4
on old "mailbox subscribe" INBOX Archive/2025 Sent

# ------------------------------------------------------------ the first copy

on new backup -R "maildir:$root/old/Maildir" > "$root/backup.out" 2>&1 &&
  pass "doveadm backup -R from the Maildir" ||
  { fail "doveadm backup -R from the Maildir"; cat "$root/backup.out"; }

summary old > "$root/old.summary"
summary new > "$root/new.summary"
expect "every folder, message, uid and flag came over" \
  "$(cat "$root/old.summary")" "$(cat "$root/new.summary")"
expect "uidvalidity kept, so clients keep their caches" \
  "$(on old "mailbox status" uidvalidity INBOX)" \
  "$(on new "mailbox status" uidvalidity INBOX)"
expect "subscriptions too" "$(on old "mailbox list" -s | sort | xargs)" \
  "$(on new "mailbox list" -s | sort | xargs)"
on old fetch text mailbox INBOX uid 2 > "$root/old.text"
on new fetch text mailbox INBOX uid 2 > "$root/new.text"
cmp -s "$root/old.text" "$root/new.text" && pass "bodies byte for byte" ||
  fail "bodies byte for byte"

# --------------------------------------------- the old one goes on, a while

message "inbox 6" | on old save -m INBOX
on old "flags add" '\Seen' mailbox INBOX uid 5
on old expunge mailbox Archive/2025 uid 1
on new backup -R "maildir:$root/old/Maildir" > "$root/sync.out" 2>&1 &&
  pass "doveadm backup -R again, later" ||
  { fail "doveadm backup -R again, later"; cat "$root/sync.out"; }
summary old > "$root/old.summary"
summary new > "$root/new.summary"
expect "what changed on the old one since is on the new one" \
  "$(cat "$root/old.summary")" "$(cat "$root/new.summary")"

# again, nothing changed: nothing to do
on new backup -R "maildir:$root/old/Maildir" > "$root/sync2.out" 2>&1
expect "a sync with nothing changed changes nothing" \
  "$(cat "$root/new.summary")" "$(summary new)"

for box in INBOX Archive/2025 Archive Sent; do
  on new "mailbox delete" "$box" > /dev/null 2>&1
done

for side in old new; do
  if grep -q "Panic\|Fatal" "$root/$side/dovecot.log" 2>/dev/null; then
    fail "log of $side is clean"
    grep "Panic\|Fatal" "$root/$side/dovecot.log" | head -5
  fi
done

echo
if [ $failed -eq 0 ]; then echo "all passed"; else echo "$failed failed"; fi
exit $failed
