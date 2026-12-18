#!/bin/sh
# The s3 fs against a running MinIO (or any S3), through doveadm.
#
#   DMS3_URL     endpoint            default http://127.0.0.1:9000
#   DMS3_BUCKET  bucket              default mail
#   DMS3_KEY / DMS3_SECRET           default dms3test / dms3test-secret
#   DOVECOT      installed Dovecot   default .deps/dovecot
#
# Both address styles are run; virtual-hosted needs the server to know its
# domain (MinIO: MINIO_DOMAIN=localhost) and a name that resolves to it.
set -u

here=$(cd "$(dirname "$0")" && pwd)
top=$(dirname "$here")
DOVECOT=${DOVECOT:-$top/.deps/dovecot}
DMS3_URL=${DMS3_URL:-http://127.0.0.1:9000}
DMS3_VHOST_URL=${DMS3_VHOST_URL:-http://localhost:9000}
DMS3_BUCKET=${DMS3_BUCKET:-mail}
DMS3_KEY=${DMS3_KEY:-dms3test}
DMS3_SECRET=${DMS3_SECRET:-dms3test-secret}

root=$(mktemp -d "${TMPDIR:-/tmp}/dms3-test.XXXXXX")
[ -n "${DMS3_KEEP:-}" ] || trap 'rm -rf "$root"' EXIT
mkdir -p "$root/run" "$root/state" "$root/mail"

failed=0
pass() { printf 'ok   %s\n' "$1"; }
fail() { printf 'FAIL %s\n' "$1"; failed=$((failed + 1)); }
expect() { # name expected actual
  if [ "$2" = "$3" ]; then pass "$1"; else
    fail "$1"; printf '     wanted: %s\n     got:    %s\n' "$2" "$3"; fi
}

configure() { # url virtual-host secret prefix
  cat > "$root/dovecot.conf" <<EOF
dovecot_config_version = 2.4.0
dovecot_storage_version = 2.4.0
base_dir = $root/run
state_dir = $root/state
log_path = $root/dovecot.log
default_internal_user = $(id -un)
default_internal_group = $(id -gn)
default_login_user = $(id -un)

mail_driver = sdbox
mail_path = $root/mail
mail_uid = $(id -u)
mail_gid = $(id -g)
mail_ext_attachment_path = attachments
mail_ext_attachment_min_size = 1k

mail_ext_attachment {
  fs s3 {
    fs_s3_url = $1
    fs_s3_bucket = $DMS3_BUCKET
    fs_s3_virtual_host = $2
    fs_s3_access_key = $DMS3_KEY
    fs_s3_secret_key = $3
    fs_s3_prefix = $4
  }
}
EOF
}

adm() { "$DOVECOT/bin/doveadm" -c "$root/dovecot.conf" "$@"; }

printf 'hello s3\n' > "$root/small"
head -c 300000 /dev/urandom > "$root/big"

for style in path virtual; do

  if [ $style = path ]; then url=$DMS3_URL vhost=no
  else url=$DMS3_VHOST_URL vhost=yes; fi

  prefix="fs-test-$style-$$/"
  configure "$url" $vhost "$DMS3_SECRET" "$prefix"
  fs=mail_ext_attachment

  adm fs put -m color=blue "$fs" "$root/small" a/one && pass "$style put" ||
    fail "$style put"
  expect "$style get" "hello s3" "$(adm fs get $fs a/one)"
  expect "$style stat" "a/one size=9" "$(adm fs stat $fs a/one)"
  expect "$style metadata" "color=blue" \
    "$(adm fs metadata $fs a/one | grep -v '^:/')"

  adm fs put "$fs" "$root/big" a/big
  adm fs get "$fs" a/big > "$root/big.back"
  cmp -s "$root/big" "$root/big.back" && pass "$style 300k round trip" ||
    fail "$style 300k round trip"

  adm fs copy "$fs" a/one a/two
  expect "$style copy keeps metadata" "color=blue" \
    "$(adm fs metadata $fs a/two | grep -v '^:/')"

  adm fs put "$fs" "$root/small" a/deep/three
  expect "$style iter" "big one two" "$(adm fs iter $fs a | sort | xargs)"
  expect "$style iter-dirs" "deep" "$(adm fs iter-dirs $fs a | xargs)"

  adm fs stat "$fs" a/missing > /dev/null 2>&1
  expect "$style missing is not found (68)" 68 $?

  adm fs delete "$fs" a/one && pass "$style delete" || fail "$style delete"
  adm fs delete "$fs" a/one && pass "$style delete twice" ||
    fail "$style delete twice"
  adm fs delete -R "$fs" a
  expect "$style delete -R" "" "$(adm fs iter $fs a | xargs)"
done

# wrong secret: refused, and said so
configure "$DMS3_URL" no wrong-secret "fs-test-denied-$$/"
out=$(adm fs get mail_ext_attachment a/one 2>&1)
case $out in
  *403*) pass "wrong secret refused with 403" ;;
  *) fail "wrong secret refused with 403"; printf '     got: %s\n' "$out" ;;
esac

# sdbox with its attachments in S3: a message with a big part is saved,
# read back whole, and the part is an object in the bucket.
prefix="mail-test-$$/"
configure "$DMS3_URL" no "$DMS3_SECRET" "$prefix"
{
  printf 'From: a@example.com\nTo: b@example.com\nSubject: s3 attachment\n'
  printf 'MIME-Version: 1.0\nContent-Type: multipart/mixed; boundary=XX\n\n'
  printf -- '--XX\nContent-Type: text/plain\n\nbody text\n'
  printf -- '--XX\nContent-Type: application/octet-stream\n'
  printf 'Content-Transfer-Encoding: base64\n\n'
  base64 -w 76 "$root/big"
  printf -- '--XX--\n'
} > "$root/message"

USER=tester HOME=$root adm save --no-userdb-lookup -m INBOX < "$root/message" && pass "sdbox save" ||
  fail "sdbox save"
USER=tester HOME=$root adm fetch --no-userdb-lookup text mailbox INBOX all | sed '1d' > "$root/message.back"
cmp -s "$root/message" "$root/message.back" && pass "sdbox read back whole" ||
  fail "sdbox read back whole"

# what stays on disk is the message without its attachment
local=$(find "$root/mail" -name 'u.*' -exec cat {} + | wc -c)
[ "$local" -lt 20000 ] &&
  pass "dbox file on disk is small ($local bytes for a 405k message)" ||
  fail "dbox file on disk is small ($local bytes)"

deep=$(docker exec dms3-minio sh -c \
  "mc ls -r local/$DMS3_BUCKET/$prefix 2>/dev/null | wc -l" 2>/dev/null ||
  echo "?")
[ "$deep" != "?" ] && [ "$deep" -ge 1 ] &&
  pass "attachment stored in S3 ($deep object(s) under $prefix)" ||
  fail "attachment stored in S3 (found: $deep)"

USER=tester HOME=$root adm expunge --no-userdb-lookup mailbox INBOX all
adm fs delete -R mail_ext_attachment "" > /dev/null 2>&1

echo
if [ $failed -eq 0 ]; then echo "all passed"; else echo "$failed failed"; fi
exit $failed
