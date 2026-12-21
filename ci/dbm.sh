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

VERSION=v0.8.1
# one release per architecture, the one this runs on
ARCH=$(uname -m)
case $ARCH in
  x86_64) SHA256=a091e8987a5a83f2938a332051f4bf2729237c121b138403838315f311d94289 ;;
  aarch64) SHA256=5b2d7e82c00ecbc96d4fa7e536908a08871d30b1536e961447329a7ca668e735 ;;
  *) echo "meta-db-migrate has no release for $ARCH" >&2; exit 1 ;;
esac
NAME=meta-db-migrate-$VERSION-linux-$ARCH-glibc2.39.tar.gz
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
