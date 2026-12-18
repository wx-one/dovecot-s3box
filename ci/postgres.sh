#!/bin/sh
# A PostgreSQL in Docker (dms3-pg, port 25432) with the database s3box and
# its schema, for running the suites on PostgreSQL instead of CockroachDB:
#
#   ci/postgres.sh
#   S3BOX_DB='host=127.0.0.1 port=25432 user=postgres dbname=s3box sslmode=disable' \
#   SQL='docker exec dms3-pg psql -U postgres -d s3box -At -c' test/s3box.sh
#
# The schema comes from build/s3box-migrate, so `make` first.
set -eu
cd "$(dirname "$0")/.."
top=$(pwd)

PG_IMAGE=postgres:17@sha256:2c8b5bd9fc09bfde001dd6a6f7cd19294a20be098d555b64c945a1de8a233a49

docker run -d -q --name dms3-pg -p 127.0.0.1:25432:5432 \
  -e POSTGRES_HOST_AUTH_METHOD=trust "$PG_IMAGE" > /dev/null

for _ in $(seq 60); do
  docker exec dms3-pg pg_isready -U postgres -q 2> /dev/null &&
    docker exec dms3-pg psql -U postgres -qc 'select 1' > /dev/null 2>&1 &&
    break
  sleep 1
done

docker exec dms3-pg psql -U postgres -qc 'create database s3box'
# DATABASE_URL counts where there is no database.json: not in db/
(cd / && DATABASE_URL='postgres://postgres@127.0.0.1:25432/s3box?sslmode=disable' \
  "$top/build/s3box-migrate" up --migrations-dir "$top/db/migrations")
echo "services: dms3-pg ready"
