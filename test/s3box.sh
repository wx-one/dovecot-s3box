#!/bin/sh
# s3box with two hosts on one mailbox: two Dovecot configurations with an
# index directory each, one CockroachDB and one S3 bucket between them.
#
#   S3BOX_DB     libpq conninfo      default the dms3-crdb test container
#   SQL          a command printing the rows of the statement it gets last,
#                no header; default cockroach sql in dms3-crdb. PostgreSQL:
#                SQL='psql -h 127.0.0.1 -U postgres -d s3box -At -c'
#   DMS3_URL / DMS3_BUCKET / DMS3_KEY / DMS3_SECRET   as in run.sh
#   DOVECOT      installed Dovecot   default .deps/dovecot
#
# The database needs the schema: build/s3box-migrate up (see the README).
set -u
# sort as the CI does, wherever it runs
LC_ALL=C
export LC_ALL

here=$(cd "$(dirname "$0")" && pwd)
top=$(dirname "$here")
DOVECOT=${DOVECOT:-$top/.deps/dovecot}
S3BOX_DB=${S3BOX_DB:-host=127.0.0.1 port=26260 user=root dbname=s3box sslmode=disable}
SQL=${SQL:-}
DMS3_URL=${DMS3_URL:-http://127.0.0.1:9000}
DMS3_BUCKET=${DMS3_BUCKET:-mail}
DMS3_KEY=${DMS3_KEY:-dms3test}
DMS3_SECRET=${DMS3_SECRET:-dms3test-secret}

root=$(mktemp -d "${TMPDIR:-/tmp}/s3box-test.XXXXXX")
[ -n "${DMS3_KEEP:-}" ] || trap 'rm -rf "$root"' EXIT

user="s3box-test-$$"
prefix="s3box-test-$$/"

failed=0
pass() { printf 'ok   %s\n' "$1"; }
fail() { printf 'FAIL %s\n' "$1"; failed=$((failed + 1)); }
sql() { # statement: its rows
  if [ -n "$SQL" ]; then
    $SQL "$1" 2>/dev/null
  else
    docker exec dms3-crdb ./cockroach sql --insecure -d s3box --format=tsv \
      -e "$1" 2>/dev/null | sed 1d
  fi
}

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
mail_path = $root/$host/mail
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

# on HOST "COMMAND [SUBCOMMAND]" args...
on() {
  host=$1
  cmd=$2
  shift 2
  # shellcheck disable=SC2086 # the command's words, split on purpose
  USER=$user HOME="$root/$host" "$DOVECOT/bin/doveadm" -c "$root/$host.conf" \
    $cmd --no-userdb-lookup "$@"
}

objects() {
  docker exec dms3-minio sh -c \
    "mc ls -r local/$DMS3_BUCKET/${prefix}m/ 2>/dev/null | wc -l" 2>/dev/null |
    tr -d ' ' || echo "?"
}

message() { # subject [body]
  printf 'From: a@example.com\nTo: b@example.com\nSubject: %s\n\n%s\n' \
    "$1" "${2:-body of $1}"
}

uids() { # host mailbox
  on "$1" search mailbox "$2" all | awk '{print $2}' | xargs
}

# ---------------------------------------------------------------- saving

message one > "$root/one"
message two > "$root/two"
on a save -m INBOX < "$root/one" && on a save -m INBOX < "$root/two" &&
  pass "save two messages on a" || fail "save two messages on a"

expect "b sees both, uids 1 2" "1 2" "$(uids b INBOX)"
on b fetch text mailbox INBOX uid 2 | sed '1d' > "$root/two.back"
cmp -s "$root/two" "$root/two.back" && pass "b reads a's message whole" ||
  fail "b reads a's message whole"
expect "one object per message" 2 "$(objects)"

head -c 300000 /dev/urandom | base64 -w 76 > "$root/bigbody"
message big "$(cat "$root/bigbody")" > "$root/big"
on b save -m INBOX < "$root/big"
on a fetch text mailbox INBOX uid 3 | sed '1d' > "$root/big.back"
cmp -s "$root/big" "$root/big.back" && pass "400k saved on b, read on a" ||
  fail "400k saved on b, read on a"

# ----------------------------------------------------------------- flags

on a "flags add" '\Seen' mailbox INBOX uid 1
expect "a's \\Seen shows on b" '\Seen' \
  "$(on b fetch flags mailbox INBOX uid 1 | sed -n 's/^flags: //p' |
    tr ' ' '\n' | grep -v Recent | paste -sd ' ')"

on b "flags add" 'Work $Label1' mailbox INBOX uid 2
expect "b's keywords show on a" 'Work $Label1' \
  "$(on a fetch flags mailbox INBOX uid 2 | sed -n 's/^flags: //p' |
    tr ' ' '\n' | grep -v Recent | sort -r | paste -sd ' ')"

# both at once on one message: deltas, so both survive
on a "flags add" '\Flagged' mailbox INBOX uid 1 &
on b "flags add" '\Answered' mailbox INBOX uid 1 &
wait
expect "flags set on both hosts at once both stay" \
  '\Answered \Flagged \Seen' \
  "$(on a fetch flags mailbox INBOX uid 1 | sed -n 's/^flags: //p' |
    tr ' ' '\n' | grep -v Recent | sort | paste -sd ' ')"

on b "flags remove" 'Work' mailbox INBOX uid 2
expect "keyword removed on b is gone on a" '$Label1' \
  "$(on a fetch flags mailbox INBOX uid 2 | sed -n 's/^flags: //p' |
    tr ' ' '\n' | grep -v Recent | paste -sd ' ')"

# ------------------------------------------------------------ concurrency

for i in 1 2 3 4 5; do
  message "a$i" > "$root/a$i"
  message "b$i" > "$root/b$i"
  on a save -m INBOX < "$root/a$i" &
  on b save -m INBOX < "$root/b$i" &
done
wait

expect "ten saves at once on two hosts: uids 4..13, none twice" \
  "1 2 3 4 5 6 7 8 9 10 11 12 13" "$(uids a INBOX)"
expect "and the other host agrees" "$(uids a INBOX)" "$(uids b INBOX)"
expect "every subject arrived once" \
  "a1 a2 a3 a4 a5 b1 b2 b3 b4 b5 big one two" \
  "$(on b fetch hdr.subject mailbox INBOX all |
    sed -n 's/^hdr.subject: //p' | sort | xargs)"

# ------------------------------------------------------- folders, copy, move

on a "mailbox create" Archive && pass "create Archive on a" ||
  fail "create Archive on a"
expect "b lists it" "Archive INBOX" "$(on b "mailbox list" | sort | xargs)"

on a "mailbox create" Archive > /dev/null 2>&1
expect "creating it again is refused" 1 "$([ $? -ne 0 ] && echo 1)"

before=$(objects)
on b copy Archive mailbox INBOX uid 1:2
expect "copy on b: a sees two in Archive" "1 2" "$(uids a Archive)"
expect "copy writes no object" "$before" "$(objects)"
expect "copy keeps flags" '\Answered \Flagged \Seen' \
  "$(on a fetch flags mailbox Archive uid 1 | sed -n 's/^flags: //p' |
    tr ' ' '\n' | grep -v Recent | sort | paste -sd ' ')"

on a move Archive mailbox INBOX subject b1
expect "move on a: b sees it in Archive" "b1" \
  "$(on b fetch hdr.subject mailbox Archive uid 3 |
    sed -n 's/^hdr.subject: //p')"
expect "and no longer in INBOX" "" \
  "$(on b search mailbox INBOX subject b1 | xargs)"

# --------------------------------------------------------------- expunge

on b expunge mailbox INBOX uid 1
expect "expunged on b, gone on a" "" "$(on a search mailbox INBOX uid 1 | xargs)"
expect "its copy in Archive is still there" \
  "$(on a fetch text mailbox Archive uid 1 | sed '1d' | md5sum)" \
  "$(md5sum < "$root/one")"
expect "the object stays while the copy needs it" "$before" "$(objects)"

on a expunge mailbox Archive uid 1
expect "last reference gone: the object goes" "$((before - 1))" "$(objects)"

# ------------------------------------------------------ the index is a cache

rm -rf "$root/b/mail"
expect "b without any index: folders back" "Archive INBOX" \
  "$(on b "mailbox list" | sort | xargs)"
expect "messages back, same uids" "$(uids a INBOX)" "$(uids b INBOX)"
expect "flags back" '$Label1' \
  "$(on b fetch flags mailbox INBOX uid 2 | sed -n 's/^flags: //p' |
    tr ' ' '\n' | grep -v Recent | paste -sd ' ')"

on a force-resync INBOX && pass "force-resync on a" || fail "force-resync on a"
expect "nothing lost by it" "$(uids b INBOX)" "$(uids a INBOX)"

# ------------------------------------------------------ rename and delete

on a "mailbox create" Projects/Old
on a "mailbox rename" Projects Done && pass "rename with a child on a" ||
  fail "rename with a child on a"
expect "b lists the new names" "Archive Done Done/Old INBOX" \
  "$(on b "mailbox list" | sort | xargs)"

before=$(objects)
on b "mailbox delete" Archive && pass "delete Archive on b" ||
  fail "delete Archive on b"
expect "a no longer lists it" "Done Done/Old INBOX" \
  "$(on a "mailbox list" | sort | xargs)"
expect "its own objects went with it" "$((before - 1))" "$(objects)"

on a "mailbox create" Archive
expect "a new Archive starts empty" "" "$(uids b Archive)"

# ------------------------------------------------------------------ import

# fifty messages from an mbox, one transaction: their rows in one go
for i in $(seq 1 50); do
  printf 'From sender@example.com Thu Dec 17 10:00:00 2026\n'
  printf 'Subject: bulk %s\n\nbulk body %s, with words, commas and all\n\n' \
    "$i" "$i"
done > "$root/bulk.mbox"
mkdir -p "$root/mbox" && mv "$root/bulk.mbox" "$root/mbox/bulk"
on a import -s "mbox:$root/mbox" "" mailbox bulk all &&
  pass "import of fifty on a" || fail "import of fifty on a"
expect "b sees all fifty, in order" "$(seq 1 50 | sed 's/^/bulk /' |
  paste -sd ' ')" \
  "$(on b fetch hdr.subject mailbox bulk all |
    sed -n 's/^hdr.subject: //p' | paste -sd ' ')"
expect "and reads one of them" "bulk body 37, with words, commas and all" \
  "$(on b fetch body mailbox bulk subject 'bulk 37' | sed -n 2p)"
before=$(objects)
on b "mailbox delete" bulk
expect "deleting it on b takes its fifty objects" "$((before - 50))" "$(objects)"

# ---------------------------------------------------------------- modseqs

db_highest() { # mailbox
  sql "select highest_modseq from mailboxes
       where user_name = '$user' and name = '$1'"
}

on a "flags add" '\Draft' mailbox INBOX uid 2
on b "flags remove" '\Draft' mailbox INBOX uid 2
on a "flags add" 'Later' mailbox INBOX uid 3
expect "every message has the same modseq on both hosts" \
  "$(on a fetch 'uid modseq' mailbox INBOX all | paste -sd ' ')" \
  "$(on b fetch 'uid modseq' mailbox INBOX all | paste -sd ' ')"
expect "HIGHESTMODSEQ is the database's on a" "$(db_highest INBOX)" \
  "$(on a "mailbox status" highestmodseq INBOX | sed 's/.*=//')"
expect "and on b" "$(db_highest INBOX)" \
  "$(on b "mailbox status" highestmodseq INBOX | sed 's/.*=//')"
expect "the last change carries the highest modseq" "$(db_highest INBOX)" \
  "$(on b fetch modseq mailbox INBOX uid 3 | sed -n 's/^modseq: //p')"

# ---------------------------------------------------------- subscriptions

on a "mailbox subscribe" INBOX Archive
# bulk: the import subscribed what it made
expect "subscribed on a, b lists them subscribed" "Archive INBOX bulk" \
  "$(on b "mailbox list" -s | sort | paste -sd ' ')"
on b "mailbox unsubscribe" Archive
expect "unsubscribed on b, gone from a's list too" "INBOX bulk" \
  "$(on a "mailbox list" -s | sort | paste -sd ' ')"
rm -rf "$root/b/mail"
expect "b without its files still knows them" "INBOX bulk" \
  "$(on b "mailbox list" -s | sort | paste -sd ' ')"

# ------------------------------------------------- folders during a session

on b "mailbox create" Doomed
{
  printf 'a LIST "" "*"\r\n'
  sleep 2
  on b "mailbox create" Live
  on b "mailbox delete" Doomed
  printf 'b LIST "" "*"\r\n'
  sleep 1
  printf 'c LOGOUT\r\n'
} | USER=$user HOME="$root/a" "$DOVECOT/libexec/dovecot/imap" \
  -c "$root/a.conf" > "$root/list.out" 2>&1
expect "a session on a lists what b created and not what it deleted" \
  "Live" \
  "$(tr -d '\r' < "$root/list.out" | sed -n '/^a OK/,/^b OK/p' |
    awk '/^\* LIST/ {print $NF}' | grep -xE 'Live|Doomed' |
    paste -sd ' ')"
expect "and before, it had Doomed" "Doomed" \
  "$(tr -d '\r' < "$root/list.out" | sed -n '1,/^a OK/p' |
    awk '/^\* LIST/ {print $NF}' | grep -xE 'Live|Doomed' |
    paste -sd ' ')"
on a "mailbox delete" Live

# ------------------------------------------------------------------ IDLE

# an IMAP session on a, idling in INBOX, hears of a message b saves
count=$(uids a INBOX | wc -w)
{
  printf 'a SELECT INBOX\r\n'
  sleep 1
  printf 'b IDLE\r\n'
  sleep 2
  message idle > "$root/idle"
  on b save -m INBOX < "$root/idle"
  sleep 8
  printf 'DONE\r\n'
  printf 'c LOGOUT\r\n'
} | USER=$user HOME="$root/a" "$DOVECOT/libexec/dovecot/imap" \
  -c "$root/a.conf" > "$root/idle.out" 2>&1
expect "IDLE on a hears of b's save" "* $((count + 1)) EXISTS" \
  "$(grep -a "EXISTS" "$root/idle.out" | tr -d '\r' | tail -1)"

# ---------------------------------------------------------------- janitor

janitor() {
  S3BOX_DB="$S3BOX_DB" S3BOX_S3_URL="$DMS3_URL" S3BOX_S3_BUCKET="$DMS3_BUCKET" \
    S3BOX_S3_ACCESS_KEY="$DMS3_KEY" S3BOX_S3_SECRET_KEY="$DMS3_SECRET" \
    S3BOX_S3_PREFIX="$prefix" "$top/build/s3box-janitor" "$@"
}

# b knows a message, a expunges it, the tombstone goes before b looks again
message ghost > "$root/ghost"
on a save -m INBOX < "$root/ghost"
ghost=$(on b search mailbox INBOX subject ghost | awk '{print $2}')
on a expunge mailbox INBOX uid "$ghost"

# an object a save uploaded and never committed
stray=$(head -c 16 /dev/urandom | od -An -tx1 | tr -d ' \n')
docker exec dms3-minio sh -c "echo stray | mc pipe -q \
  local/$DMS3_BUCKET/${prefix}m/$stray" > /dev/null 2>&1
before=$(objects)

expect "a dry run removes nothing" "$before" \
  "$(janitor --dry-run > /dev/null; objects)"
sleep 1
janitor --tombstone-days 0 --grace-hours 1 > "$root/janitor.out" 2>&1
expect "within the grace, the stray object stays" "$before" "$(objects)"
janitor --tombstone-days 0 --grace-hours 0 > "$root/janitor.out" 2>&1 &&
  pass "janitor runs clean" || fail "janitor runs clean"
expect "past it, the stray object goes and nothing else" "$((before - 1))" \
  "$(objects)"
expect "the tombstones are gone" 0 \
  "$(sql "select count(*) from messages m join mailboxes b on b.id = m.mailbox_id
         where b.user_name = '$user' and m.expunged")"
expect "b, which never saw the expunge, drops the message all the same" "" \
  "$(on b search mailbox INBOX uid "$ghost" | xargs)"
expect "and keeps the rest" "$(uids a INBOX)" "$(uids b INBOX)"
expect "every message still reads" "" \
  "$(on b fetch text mailbox INBOX all > /dev/null 2>"$root/read.err";
    cat "$root/read.err")"

# ------------------------------------------------------------------ quota

# two more hosts with the quota plugin: a limit counts across both
quser="$user-quota"
for host in a b; do
  mkdir -p "$root/q$host/run" "$root/q$host/state"
  sed -e "s#$root/$host/#$root/q$host/#g" \
      -e "s#^mail_plugins {#mail_plugins {\n  quota = yes#" \
      "$root/$host.conf" > "$root/q$host.conf"
  cat >> "$root/q$host.conf" <<EOF
quota "User quota" {
  quota_driver = count
  quota_message_count = 3
}
EOF
done
onq() {
  host=$1
  cmd=$2
  shift 2
  # shellcheck disable=SC2086
  USER=$quser HOME="$root/q$host" "$DOVECOT/bin/doveadm" \
    -c "$root/q$host.conf" $cmd --no-userdb-lookup "$@"
}
for i in 1 2; do message "q$i" | onq a save -m INBOX; done
message q3 | onq b save -m INBOX
message q4 | onq a save -m INBOX > /dev/null 2>&1
expect "the fourth is refused on a, three saved on two hosts" 3 \
  "$(onq b search mailbox INBOX all | wc -l)"
expect "b reports the quota as full" "3 3" \
  "$(onq b "quota get" | awk '$3 == "MESSAGE" {print $4, $5}')"
onq a expunge mailbox INBOX all
expect "after expunges on a, b has room again" 0 \
  "$(message q5 | onq b save -m INBOX; echo $?)"
onq a "mailbox delete" INBOX > /dev/null 2>&1

# ------------------------------------------------------- ACLs and METADATA

# two more hosts with the ACL plugin, acl_driver = s3box and dict s3box
auser="$user-acl"
for host in a b; do
  mkdir -p "$root/acl$host/run" "$root/acl$host/state"
  sed -e "s#$root/$host/#$root/acl$host/#g" \
      -e "s#^mail_plugins {#mail_plugins {\n  acl = yes#" \
      "$root/$host.conf" > "$root/acl$host.conf"
  cat >> "$root/acl$host.conf" <<EOF
acl_driver = s3box
mail_attribute {
  dict s3box {
  }
}
EOF
done
ona() {
  host=$1
  cmd=$2
  shift 2
  # shellcheck disable=SC2086
  USER=$auser HOME="$root/acl$host" "$DOVECOT/bin/doveadm" \
    -c "$root/acl$host.conf" $cmd --no-userdb-lookup "$@"
}
ona a "mailbox create" Team
ona a "acl set" Team user=colleague lookup read
expect "an ACL set on a is read on b" "user=colleague - lookup read" \
  "$(ona b "acl get" Team | awk '$1 == "user=colleague" {$1=$1; print}')"
ona b "acl add" Team user=colleague write-seen
ona a "acl set" Team user=other lookup &
ona b "acl add" Team user=colleague write &
wait
expect "changes from both hosts at once both count" \
  "user=colleague - lookup read write write-seen|user=other - lookup" \
  "$(ona a "acl get" Team | awk '$1 ~ /^user=/ {$1=$1; print}' | sort |
    paste -sd '|')"
ona b "acl delete" Team user=other
expect "removed on b, gone on a" "" \
  "$(ona a "acl get" Team | grep 'user=other')"

ona a "mailbox metadata set" Team /private/comment "set on a"
expect "METADATA set on a is read on b" "set on a" \
  "$(ona b "mailbox metadata get" Team /private/comment)"
ona b "mailbox metadata unset" Team /private/comment
expect "unset on b, gone on a" "" \
  "$(ona a "mailbox metadata get" Team /private/comment 2>/dev/null)"
ona a "mailbox delete" Team > /dev/null 2>&1

# ---------------------------------------------------------- shared folders

# a shared namespace needs the owner from the userdb: a running Dovecot per
# host, without protocols, for doveadm's userdb lookups
alice="$user-alice"
bob="$user-bob"
for host in a b; do
  mkdir -p "$root/sh$host/run" "$root/sh$host/state"
  cat > "$root/sh$host.conf" <<EOF
dovecot_config_version = 2.4.0
dovecot_storage_version = 2.4.0
base_dir = $root/sh$host/run
state_dir = $root/sh$host/state
log_path = $root/sh$host/dovecot.log
default_internal_user = $(id -un)
default_internal_group = $(id -gn)
default_login_user = $(id -un)
protocols {
}
mail_uid = $(id -u)
mail_gid = $(id -g)
passdb static {
  fields {
    password = secret
  }
}
userdb static {
  userdb_static_allow_all_users = yes
  fields {
    home = $root/sh$host/home/%{user}
  }
}
mail_plugins {
  acl = yes
  s3box = yes
}
mail_driver = s3box
mail_home = $root/sh$host/home/%{user}
mail_path = %{home}/mail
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
acl_driver = s3box
acl_sharing_map {
  dict s3box {
  }
}
namespace inbox {
  inbox = yes
  separator = /
}
namespace shared {
  type = shared
  separator = /
  prefix = shared/\$user/
  mail_driver = s3box
  mail_path = %{owner_home}/mail
  list = children
  subscriptions = no
}
EOF
  "$DOVECOT/sbin/dovecot" -c "$root/sh$host.conf" > /dev/null 2>&1 < /dev/null
done
ons() { # host user "command [subcommand]" args...
  host=$1
  who=$2
  cmd=$3
  shift 3
  # shellcheck disable=SC2086
  "$DOVECOT/bin/doveadm" -c "$root/sh$host.conf" $cmd -u "$who" "$@"
}
team="shared/$alice/Team"
imap_as() { # host user command: one IMAP command in a session of user
  printf '%s\r\nz LOGOUT\r\n' "$3" |
    USER=$2 HOME="$root/sh$1/home/$2" "$DOVECOT/libexec/dovecot/imap" \
      -c "$root/sh$1.conf" 2>&1 | tr -d '\r'
}

ons a "$alice" "mailbox create" Team
message "for the team" | ons a "$alice" save -m Team
ons a "$alice" "acl set" Team "user=$bob" lookup read
expect "bob on b lists alice's folder shared on a" "$team" \
  "$(ons b "$bob" "mailbox list" | grep -x "$team")"
expect "and reads it over IMAP" "b OK" \
  "$(imap_as b "$bob" "b EXAMINE \"$team\"" | grep '^b ' | cut -c1-4)"
message "from bob" | ons b "$bob" save -m "$team" 2> /dev/null &&
  fail "bob may not write without insert" ||
  pass "bob may not write without insert"
ons a "$alice" "acl add" Team "user=$bob" insert
message "from bob" | ons b "$bob" save -m "$team" &&
  pass "with insert granted on a, bob saves on b" ||
  fail "with insert granted on a, bob saves on b"
expect "alice sees bob's message on a" "2" \
  "$(ons a "$alice" search mailbox Team all | wc -l | tr -d ' ')"
ons b "$bob" "mailbox subscribe" "$team"
expect "bob's subscription to it, made on b, is on a" "$team" \
  "$(ons a "$bob" "mailbox list" -s | grep -x "$team")"
ons a "$alice" "acl delete" Team "user=$bob"
expect "taken back on a, gone for bob on b" "" \
  "$(ons b "$bob" "mailbox list" | grep -x "$team")"
# doveadm is the administrator's and passes ACLs by design: IMAP does not
expect "and over IMAP bob can no longer open it" "b NO" \
  "$(imap_as b "$bob" "b SELECT \"$team\"" | grep '^b ' | cut -c1-4)"
ons a "$alice" "mailbox delete" Team > /dev/null 2>&1
ons a "$bob" "mailbox unsubscribe" "$team" > /dev/null 2>&1
for host in a b; do
  kill "$(cat "$root/sh$host/run/master.pid")" 2> /dev/null
  if grep -q "Panic\|Fatal" "$root/sh$host/dovecot.log" 2>/dev/null; then
    fail "shared log of $host is clean"
    grep "Panic\|Fatal" "$root/sh$host/dovecot.log" | head -5
  fi
done

# ------------------------------------------------------- big and cold

box_id() { # mailbox
  sql "select id::text from mailboxes
       where user_name = '$user' and name = '$1'"
}

# hosts c and d: no index of anything yet, small snapshots, the events logged
for host in c d; do
  mkdir -p "$root/$host/run" "$root/$host/state"
  sed -e "s#$root/a/#$root/$host/#g" "$root/a.conf" > "$root/$host.conf"
  cat >> "$root/$host.conf" <<EOF
s3box_index_snapshot = 3
EOF
done
# doveadm says what s3box did with -D, on stderr
ond() {
  host=$1
  cmd=$2
  shift 2
  # shellcheck disable=SC2086
  USER=$user HOME="$root/$host" "$DOVECOT/bin/doveadm" -D \
    -c "$root/$host.conf" $cmd --no-userdb-lookup "$@" \
    2>> "$root/$host/debug.log"
}
log_has() { # host text
  cat "$root/$1/debug.log" 2>/dev/null | grep -c "$2"
}

# STATUS of a mailbox a host has no index of: from the database, nothing built
expect "STATUS on c, a host new to INBOX, counts like a" \
  "$(on a "mailbox status" "messages unseen uidnext" INBOX)" \
  "$(ond c "mailbox status" "messages unseen uidnext" INBOX)"
expect "and builds no index for it" 0 "$(log_has c 'index rebuilt')"

# STATUS of INBOX before anything made it, a client's first command on a
# user's first login: INBOX is always there, so STATUS makes it
nuser="$user-new"
mkdir -p "$root/n/run" "$root/n/state"
sed -e "s#$root/a/#$root/n/#g" "$root/a.conf" > "$root/n.conf"
expect "STATUS of INBOX of a user nothing made yet" 0 \
  "$(USER=$nuser HOME="$root/n" "$DOVECOT/bin/doveadm" -c "$root/n.conf" \
    mailbox status --no-userdb-lookup messages INBOX | sed 's/.*=//')"
expect "and INBOX is there then" "INBOX" \
  "$(USER=$nuser HOME="$root/n" "$DOVECOT/bin/doveadm" -c "$root/n.conf" \
    mailbox list --no-userdb-lookup)"
expect "STATUS of a mailbox that is not there still says so" "" \
  "$(USER=$nuser HOME="$root/n" "$DOVECOT/bin/doveadm" -c "$root/n.conf" \
    mailbox status --no-userdb-lookup messages Nothing 2> /dev/null)"

# a delivery on c goes to the database, without loading the mailbox first
before=$(on a "mailbox status" messages INBOX | sed 's/.*=//')
message "delivered on c" | ond c save -m INBOX
expect "a save on c, still no index built there" 0 \
  "$(log_has c 'index rebuilt')"
expect "and a counts it" "$((before + 1))" \
  "$(on a "mailbox status" messages INBOX | sed 's/.*=//')"

# STATUS inside a session on a, while b saves: the list index caches
# STATUS, and must not keep what another host changed from the session
{
  printf 'a STATUS INBOX (MESSAGES UIDNEXT)\r\n'
  sleep 1
  message "while a looks" | on b save -m INBOX
  printf 'b STATUS INBOX (MESSAGES UIDNEXT)\r\n'
  sleep 1
  printf 'c LOGOUT\r\n'
} | USER=$user HOME="$root/a" "$DOVECOT/libexec/dovecot/imap" \
  -c "$root/a.conf" > "$root/status.out" 2>&1
expect "STATUS in a session on a sees b's save" \
  "$(before=$(tr -d '\r' < "$root/status.out" | grep -a '^\* STATUS' |
     sed -n 1p | sed 's/.*MESSAGES \([0-9]*\).*/\1/'); echo $((before + 1)))" \
  "$(tr -d '\r' < "$root/status.out" | grep -a '^\* STATUS' | sed -n 2p |
     sed 's/.*MESSAGES \([0-9]*\).*/\1/')"

# the first host to open it builds the index - and leaves it in S3
ond c fetch uid mailbox INBOX all > /dev/null
expect "opening INBOX on c builds its index once" 1 \
  "$(log_has c 'index rebuilt')"
expect "and stores it, being past s3box_index_snapshot" 1 \
  "$(log_has c 'index snapshot stored')"
inbox=$(box_id INBOX)
expect "as i/<mailbox id>" 1 \
  "$(docker exec dms3-minio sh -c \
    "mc ls local/$DMS3_BUCKET/${prefix}i/$inbox 2>/dev/null | wc -l" | tr -d ' ')"

# a change after it, then d - new as well - starts from the snapshot
message "after the snapshot" | on a save -m INBOX
on a "flags add" '\Flagged' mailbox INBOX uid 1
expect "d starts from the snapshot" "$(uids a INBOX)" "$(ond d search mailbox INBOX all | awk '{print $2}' | xargs)"
expect "without a rebuild" "1 0" \
  "$(log_has d 'index from its snapshot') $(log_has d 'index rebuilt')"
expect "and has what changed since" \
  "$(on a fetch flags mailbox INBOX uid 1 | sed -n 's/^flags: //p')" \
  "$(ond d fetch flags mailbox INBOX uid 1 | sed -n 's/^flags: //p')"

# a snapshot of another mailbox of the same id is no harm: d rebuilds
rm -rf "$root/d/mail"
docker exec dms3-minio sh -c "echo garbage | mc pipe -q \
  local/$DMS3_BUCKET/${prefix}i/$inbox" > /dev/null 2>&1
expect "a broken snapshot: d rebuilds and reads right" "$(uids a INBOX)" \
  "$(ond d search mailbox INBOX all | awk '{print $2}' | xargs)"

# ---------------------------------------------------- more than a batch

on a "mailbox create" Many
many=$(box_id Many)
sql "insert into messages (mailbox_id, uid, guid, flags, modseq,
                           received_at, saved_at, size)
     select '$many', g, decode(replace(gen_random_uuid()::text, '-', ''), 'hex'), 0,
            (select highest_modseq + 1 from mailboxes where id = '$many'),
            1700000000, 1700000000, 10
     from generate_series(1, 2500) as g;
     update mailboxes set next_uid = 2501, highest_modseq = highest_modseq + 1
     where id = '$many'" > /dev/null
expect "2500 rows, a sees them" 2500 \
  "$(on a "mailbox status" messages Many | sed 's/.*=//')"
on a "flags add" '\Seen' mailbox Many all
expect "\\Seen on all of them on a, in three transactions: b has it" 0 \
  "$(on b "mailbox status" unseen Many | sed 's/.*=//')"
on a expunge mailbox Many uid 1:2000
expect "2000 expunged on a: b has 500 left" 500 \
  "$(on b search mailbox Many all | wc -l | tr -d ' ')"
on b "mailbox delete" Many
expect "deleted on b, its rows go" 0 \
  "$(sql "select count(*) from messages where mailbox_id = '$many'")"

# ------------------------------------------------------------- uids run out

on a "mailbox create" Wrap
for i in 1 2 3; do message "wrap $i" | on a save -m Wrap; done
on a "flags add" '\Seen' mailbox Wrap uid 3
on a expunge mailbox Wrap uid 2
validity=$(on b "mailbox status" uidvalidity Wrap | sed 's/.*=//')
on b fetch uid mailbox Wrap all > /dev/null
sql "update mailboxes set next_uid = 4294967296
     where user_name = '$user' and name = 'Wrap'" > /dev/null
message "one too many" | on a save -m Wrap 2> "$root/wrap.err" &&
  fail "past uid 4294967295 a save is refused" ||
  pass "past uid 4294967295 a save is refused"
sql "update mailboxes set next_uid = 3000000000
     where user_name = '$user' and name = 'Wrap'" > /dev/null
message "wrap 4" | on a save -m Wrap
expect "below it, it is saved at 3000000000" "1 3 3000000000" \
  "$(uids a Wrap)"
janitor --tombstone-days 30 --grace-hours 1 > "$root/janitor.out" 2>&1
expect "the janitor renumbers it" 1 \
  "$(grep -c 'renumbered 1 mailboxes' "$root/janitor.out")"
expect "b, which had the old index, sees uids from 1" "1 2 3" \
  "$(uids b Wrap)"
expect "under a new uidvalidity" yes \
  "$([ "$(on b "mailbox status" uidvalidity Wrap | sed 's/.*=//')" \
     != "$validity" ] && echo yes)"
expect "with the flags of before" '\Seen' \
  "$(on b fetch flags mailbox Wrap uid 2 | sed -n 's/^flags: //p' |
     tr ' ' '\n' | grep -v Recent | paste -sd ' ')"
expect "and the message" 'wrap 3' \
  "$(on b fetch hdr.subject mailbox Wrap uid 2 |
     sed -n 's/^hdr.subject: //p')"
message "wrap 5" | on b save -m Wrap
expect "and saves go on from there" "1 2 3 4" "$(uids a Wrap)"
expect "the old mailbox is gone from the database" 1 \
  "$(sql "select count(*) from mailboxes
          where user_name = '$user' and name like 'Wrap%'")"
on a "mailbox delete" Wrap

# ----------------------------------------------------------- IDLE, pushed

# a host each: a mail process on b tells b's s3box-notify, which tells a's
printf 'not-so-secret\n' > "$root/notify.secret"
printf 'another-secret\n' > "$root/notify.wrong"
notifier() { # host port peer-port secret poll-seconds
  mkdir -p "$root/notify-$1"
  S3BOX_DB="$S3BOX_DB" "$top/build/s3box-notify" --dir "$root/notify-$1" \
    --port "$2" --peers "127.0.0.1:$3" --secret-file "$4" \
    --poll-seconds "$5" > /dev/null 2>> "$root/notify-$1.log" &
  echo $!
}
idle_on_a() { # what b does while a idles
  {
    printf 'a SELECT INBOX\r\n'
    sleep 1
    printf 'b IDLE\r\n'
    sleep 2
    message "$1" | on b save -m INBOX
    sleep 3
    printf 'DONE\r\n'
    printf 'c LOGOUT\r\n'
  } | USER=$user HOME="$root/a" "$DOVECOT/libexec/dovecot/imap" \
    -c "$root/a.conf" > "$root/push.out" 2>&1
  grep -a "EXISTS" "$root/push.out" | tr -d '\r' | tail -1
}

for host in a b; do
  sed -i "s#^s3box_db = .*#&\ns3box_notify_dir = $root/notify-$host#" \
    "$root/$host.conf"
done

# polling only every minute: what arrives in time came over the network
na=$(notifier a 24261 24262 "$root/notify.secret" 60)
nb=$(notifier b 24262 24261 "$root/notify.secret" 60)
sleep 1
count=$(uids a INBOX | wc -w)
expect "IDLE on a hears of b's save from b's s3box-notify" \
  "* $((count + 1)) EXISTS" "$(idle_on_a "pushed")"
expect "the session watched a file of INBOX's for it" yes \
  "$([ -f "$root/notify-a/$(box_id INBOX)" ] && echo yes)"
kill "$na" "$nb" 2> /dev/null
wait "$na" "$nb" 2> /dev/null

# b's word does not count on a (another secret): a's polling finds it
na=$(notifier a 24261 24262 "$root/notify.secret" 1)
nb=$(notifier b 24262 24261 "$root/notify.wrong" 60)
sleep 1
count=$(uids a INBOX | wc -w)
expect "with the datagram dropped, a's polling finds the save" \
  "* $((count + 1)) EXISTS" "$(idle_on_a "polled")"
kill "$na" "$nb" 2> /dev/null
wait "$na" "$nb" 2> /dev/null

for host in a b; do
  sed -i "/^s3box_notify_dir/d" "$root/$host.conf"
done

# ---------------------------------------------------------------- cleanup

for box in INBOX Archive Done/Old Done; do
  on a "mailbox delete" "$box" > /dev/null 2>&1
done
expect "a user with nothing left has no objects" 0 "$(objects)"

for host in a b c d; do
  if grep -q "Panic\|Fatal" "$root/$host/dovecot.log" 2>/dev/null; then
    fail "log of $host is clean"
    grep "Panic\|Fatal" "$root/$host/dovecot.log" | head -5
  fi
done

echo
if [ $failed -eq 0 ]; then echo "all passed"; else echo "$failed failed"; fi
exit $failed
