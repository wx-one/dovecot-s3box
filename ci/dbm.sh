#!/bin/sh
# meta-db-migrate, which builds s3box-migrate, from its release on GitHub:
# checked against its SHA-256 and unpacked into a directory of its own, with
# the meta it was built with beside it - apart from the meta s3box is built
# with (/opt/meta), whose version may differ.
#
#   ci/dbm.sh [dir]          default /opt/dbm
#
# Then: make DBM=<dir>/opt/meta-db-migrate DBM_META_ROOT=<dir>/opt/meta
#
# The release is built on Ubuntu 24.04 (glibc 2.39), as is everything here.
set -eu

VERSION=v0.8.0
SHA256=f3eeefe1985baed2a49d8d53e4693b533f98a292fdef301bdd2c76166195b259
NAME=meta-db-migrate-$VERSION-linux-x86_64-glibc2.39.tar.gz
URL=https://github.com/db-migrate/meta-db-migrate/releases/download/$VERSION/$NAME

dir=${1:-/opt/dbm}
tarball=$(mktemp)
trap 'rm -f "$tarball"' EXIT

# GitHub is not always there for its own runners: again, for two minutes
curl -fsSL --retry 12 --retry-delay 10 --retry-all-errors --connect-timeout 20 \
  -o "$tarball" "$URL"
echo "$SHA256  $tarball" | sha256sum -c --quiet -
mkdir -p "$dir"
tar -xzf "$tarball" -C "$dir"
test -x "$dir/opt/meta-db-migrate/bin/meta-migrate-build-app"
echo "meta-db-migrate $VERSION in $dir"
