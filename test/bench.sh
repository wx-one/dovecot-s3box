#!/bin/sh
# How long s3box takes with large mailboxes: a mailbox of N messages made
# directly in the database (all rows pointing at one object), then timed:
#
#   status cold   doveadm mailbox status, no local index (a new host)
#   status warm   the same again, index there
#   save cold     one message delivered into it, no local index
#   save warm     the same with the index there
#   select cold   IMAP SELECT, no local index (and none in S3)
#   select warm   IMAP SELECT, index there
#   select snap   IMAP SELECT, no local index, but the snapshot the cold
#                 one left in S3 (from s3box_index_snapshot messages, 50000)
#   delete        the mailbox deleted (up to BENCH_DELETE_MAX, 10000)
#
#   sh test/bench.sh [N ...]        default 10000 100000 500000
#
# BENCH_USER=name N: time the mailbox Big of a user made by an earlier run
# (with BENCH_KEEP=1 it is not deleted), instead of making a new one.
#
# Same environment as test/s3box.sh. Each time includes starting the process
# (doveadm or imap): compare with N = 1.
set -u

here=$(cd "$(dirname "$0")" && pwd)
top=$(dirname "$here")
DOVECOT=${DOVECOT:-$top/.deps/dovecot}
S3BOX_DB=${S3BOX_DB:-host=127.0.0.1 port=26260 user=root dbname=s3box sslmode=disable}
DMS3_URL=${DMS3_URL:-http://127.0.0.1:9000}
DMS3_BUCKET=${DMS3_BUCKET:-mail}
DMS3_KEY=${DMS3_KEY:-dms3test}
DMS3_SECRET=${DMS3_SECRET:-dms3test-secret}
SQL=${SQL:-cockroach sql --insecure --port 26260 -d s3box --format=tsv}

root=$(mktemp -d "${TMPDIR:-/tmp}/s3box-bench.XXXXXX")
trap 'rm -rf "$root"' EXIT
prefix="s3box-bench-$$/"

cat > "$root/host.conf" <<EOF
dovecot_config_version = 2.4.0
dovecot_storage_version = 2.4.0
base_dir = $root/run
state_dir = $root/state
log_path = $root/dovecot.log
default_internal_user = $(id -un)
default_internal_group = $(id -gn)
default_login_user = $(id -un)
mail_uid = $(id -u)
mail_gid = $(id -g)
mail_plugins {
  s3box = yes
}
mail_driver = s3box
mail_path = $root/mail/%{user}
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
mkdir -p "$root/run" "$root/state"

as() { # user "command [subcommand]" args...
  who=$1
  cmd=$2
  shift 2
  # shellcheck disable=SC2086
  USER=$who HOME="$root" "$DOVECOT/bin/doveadm" -c "$root/host.conf" \
    $cmd --no-userdb-lookup "$@"
}

ms() { # command...: its wall time in milliseconds
  start=$(date +%s%N)
  "$@" > /dev/null 2>&1
  echo $((($(date +%s%N) - start) / 1000000))
}

select_big() { # user
  printf 'a SELECT Big\r\nb LOGOUT\r\n' |
    USER=$1 HOME="$root" "$DOVECOT/libexec/dovecot/imap" -c "$root/host.conf"
}

message() {
  printf 'From: a@example.com\nSubject: bench\n\nbody\n'
}

printf '%10s %12s %12s %10s %10s %12s %12s %12s %10s\n' messages \
  "status cold" "status warm" "save cold" "save warm" "select cold" \
  "select warm" "select snap" delete

for n in ${*:-10000 100000 500000}; do
  who=${BENCH_USER:-s3box-bench-$$-$n}
  if [ -z "${BENCH_USER:-}" ]; then
    as "$who" "mailbox create" Big
    message | as "$who" save -m Big

    # n - 1 more rows, each with a guid of its own (no object behind them:
    # only the first is ever read), every third one \Seen; in blocks, as a
    # bulk insert of hundreds of thousands is a benchmark of its own
    from=2
    while [ $from -le "$n" ]; do
      to=$((from + 9999))
      [ $to -le "$n" ] || to=$n
      $SQL -e "
        with box as (select id, highest_modseq from mailboxes
                     where user_name = '$who' and name = 'Big'),
             one as (select size, received_at from messages
                     where mailbox_id = (select id from box) and uid = 1)
        insert into messages (mailbox_id, uid, guid, flags, modseq,
                              received_at, saved_at, size)
        select (select id from box), g, gen_random_uuid()::bytes,
               case when g % 3 = 0 then 8 else 0 end,
               (select highest_modseq from box),
               (select received_at from one), (select received_at from one),
               (select size from one)
        from generate_series($from, $to) as g" > /dev/null
      from=$((to + 1))
    done
    $SQL -e "update mailboxes set next_uid = $n + 1
             where user_name = '$who' and name = 'Big'" > /dev/null

  fi

  # the rows read once: what a bulk insert leaves to resolve is not s3box's
  $SQL -e "select count(*) from messages
           where mailbox_id = (select id from mailboxes
                               where user_name = '$who' and name = 'Big')
             and not expunged" > /dev/null

  rm -rf "$root/mail/$who"
  sc=$(ms as "$who" "mailbox status" messages Big)
  sw=$(ms as "$who" "mailbox status" messages Big)
  rm -rf "$root/mail/$who"
  vc=$(ms sh -c "printf 'Subject: x\n\ny\n' | USER=$who HOME=$root \
    $DOVECOT/bin/doveadm -c $root/host.conf save --no-userdb-lookup -m Big")
  vw=$(ms sh -c "printf 'Subject: x\n\ny\n' | USER=$who HOME=$root \
    $DOVECOT/bin/doveadm -c $root/host.conf save --no-userdb-lookup -m Big")
  rm -rf "$root/mail/$who"
  lc=$(ms select_big "$who")
  lw=$(ms select_big "$who")
  rm -rf "$root/mail/$who"
  ls=$(ms select_big "$who")

  got=$(as "$who" "mailbox status" messages Big | sed 's/.*messages=//')
  # deleting writes every row twice: timed only up to BENCH_DELETE_MAX
  if [ -n "${BENCH_KEEP:-}" ]; then
    dl=-
  elif [ "$n" -le "${BENCH_DELETE_MAX:-10000}" ]; then
    dl=$(ms as "$who" "mailbox delete" Big)
  else
    as "$who" "mailbox delete" Big > /dev/null 2>&1
    dl=-
  fi

  printf '%10s %10sms %10sms %8sms %8sms %10sms %10sms %10sms %8sms\n' \
    "$n" "$sc" "$sw" "$vc" "$vw" "$lc" "$lw" "$ls" "$dl"
  [ "$got" = $((n + 2)) ] || echo "  (count is $got, wanted $((n + 2)))"
done
