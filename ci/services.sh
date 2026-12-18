#!/bin/sh
# What the tests run against, in Docker: a CockroachDB (dms3-crdb, port
# 26260) with the database s3box and its schema, and a MinIO (dms3-minio,
# port 9000) with the bucket mail.
#
#   ci/services.sh [minio-image]
#
# MinIO no longer publishes images: give one (the CI builds it from source,
# see .github/actions/minio), or have the container dms3-minio running
# already. The schema comes from build/s3box-migrate, so `make` first.
set -eu
cd "$(dirname "$0")/.."

CRDB_IMAGE=cockroachdb/cockroach:v24.2.4@sha256:174549965fed07dd2dcc5bf94fec99bcfc143e759330c5ff53ed9c1b32ce4a5a
minio=${1:-}

if [ -n "$minio" ]; then
  docker run -d -q --name dms3-minio -p 127.0.0.1:9000:9000 \
    -e MINIO_ROOT_USER=dms3test -e MINIO_ROOT_PASSWORD=dms3test-secret \
    -e MINIO_DOMAIN=localhost "$minio" server /data > /dev/null
fi
docker run -d -q --name dms3-crdb -p 127.0.0.1:26260:26257 \
  "$CRDB_IMAGE" start-single-node --insecure > /dev/null

for _ in $(seq 60); do
  docker exec dms3-minio mc alias set local http://127.0.0.1:9000 \
    dms3test dms3test-secret > /dev/null 2>&1 &&
    docker exec dms3-crdb ./cockroach sql --insecure -e 'select 1' \
      > /dev/null 2>&1 && break
  sleep 1
done

docker exec dms3-minio mc mb -p local/mail > /dev/null
docker exec dms3-crdb ./cockroach sql --insecure \
  -e 'create database if not exists s3box'
(cd db && ../build/s3box-migrate up)
echo "services: dms3-crdb and dms3-minio ready"
