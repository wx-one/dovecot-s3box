# Dovecot 2.4 with s3box, and s3box-notify, s3box-janitor and s3box-migrate
# beside it.
#
#   docker build -t dovecot-s3box .
#
# meta, the language s3box is written in, comes from the image wxone/meta,
# pinned by digest (ci/meta-image; see NOTICE). Both amd64 and arm64: build
# on either, natively. meta-db-migrate, which builds
# s3box-migrate, from its release on GitHub (ci/dbm.sh).
# Dovecot is built from source, with the options it is developed against: a
# plugin is only loaded by the Dovecot it was built for.

ARG META_IMAGE=wxone/meta:946da7c@sha256:eccc889d94c9be896e10e739a045d98957424ea8e24ce1e807f5a7eb0e6f60a0
ARG UBUNTU=ubuntu:24.04@sha256:b70dd3c4c01054b2d52f59986b17a9b070612a0a8eee1bc8a8dde885bd120e18
ARG DOVECOT_VERSION=2.4.5

FROM ${META_IMAGE} AS meta

# ------------------------------------------------------------------- build
FROM ${UBUNTU} AS build
ARG DOVECOT_VERSION

RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      build-essential ca-certificates pkg-config git curl \
      autoconf automake libtool gettext autopoint bison flex wget python3 file \
      libssl-dev zlib1g-dev libcurl4-openssl-dev libpq-dev \
 && rm -rf /var/lib/apt/lists/*

# meta: compiler, runtime headers and archive, where its paths point
COPY --from=meta /opt/meta /opt/meta

# meta-db-migrate, with the meta it was built with, apart from the one above
COPY ci/dbm.sh /src/
RUN sh /src/dbm.sh /opt/dbm

# Dovecot (the clone again while GitHub cannot be reached, for a minute)
RUN for try in 1 2 3 4 5 6; do \
      git clone -q --branch ${DOVECOT_VERSION} --depth 1 \
        https://github.com/dovecot/core /src/dovecot && break; \
      rm -rf /src/dovecot; sleep 10; \
    done \
 && cd /src/dovecot && ./autogen.sh > /dev/null \
 && ./configure -q --prefix=/usr/local --sysconfdir=/etc --localstatedir=/var \
      --without-shared-libs --without-ldap --without-sql --without-gssapi \
      --without-icu --without-stemmer --without-textcat --without-lua \
      --without-solr --without-flatcurve --without-libunwind > /dev/null \
 && make -j"$(nproc)" > /dev/null \
 && make install DESTDIR=/out systemdsystemunitdir=/lib/systemd/system > /dev/null \
 && make install systemdsystemunitdir=/lib/systemd/system > /dev/null

# s3box. libpq-fe.h is in /usr/include/postgresql here, which neither the
# compiler nor meta looks in; both read CPATH.
ENV CPATH=/usr/include/postgresql
COPY Makefile LICENSE NOTICE /src/s3box/
COPY src /src/s3box/src
COPY db /src/s3box/db
RUN cd /src/s3box \
 && make META=/opt/meta/meta DOVECOT=/usr/local \
      DBM=/opt/dbm/opt/meta-db-migrate DBM_META_ROOT=/opt/dbm/opt/meta \
 && install -d /out/usr/local/lib/dovecot/settings /out/usr/local/bin \
      /out/usr/share/doc/dovecot-s3box \
 && install -m 0755 build/lib20_s3box_plugin.so build/libfs_s3.so \
      /out/usr/local/lib/dovecot/ \
 && install -m 0755 build/settings/libs3box.so build/settings/libfs_s3.so \
      /out/usr/local/lib/dovecot/settings/ \
 && install -m 0755 build/s3box-janitor build/s3box-notify build/s3box-migrate \
      /out/usr/local/bin/ \
 && install -m 0644 LICENSE NOTICE /out/usr/share/doc/dovecot-s3box/ \
 && install -d /out/usr/share/doc/dovecot-s3box/dovecot \
 && install -m 0644 /src/dovecot/COPYING /src/dovecot/COPYING.LGPL \
      /src/dovecot/COPYING.MIT /src/dovecot/AUTHORS \
      /out/usr/share/doc/dovecot-s3box/dovecot/ \
 && rm -rf /out/usr/local/include /out/usr/local/share/doc \
 && find /out -name '*.a' -delete -o -name '*.la' -delete \
 && find /out -type f -perm -u+x -exec sh -c \
      'file -b "$1" | grep -q ELF && strip --strip-unneeded "$1"' _ {} \;

# ----------------------------------------------------------------- runtime
FROM ${UBUNTU}

LABEL org.opencontainers.image.title="dovecot-s3box" \
      org.opencontainers.image.description="Dovecot 2.4 with s3box: messages in S3, mail state in CockroachDB" \
      org.opencontainers.image.source="https://github.com/wx-one/dovecot-s3box" \
      org.opencontainers.image.licenses="EUPL-1.2" \
      org.opencontainers.image.vendor="WizardTales GmbH"

RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      ca-certificates libssl3t64 zlib1g libcurl4t64 libpq5 tini \
 && rm -rf /var/lib/apt/lists/* \
 && groupadd -r dovecot && useradd -r -g dovecot -d /nonexistent -s /usr/sbin/nologin dovecot \
 && groupadd -r dovenull && useradd -r -g dovenull -d /nonexistent -s /usr/sbin/nologin dovenull \
 && groupadd -g 5000 vmail && useradd -u 5000 -g vmail -d /var/lib/s3box -s /usr/sbin/nologin vmail \
 && install -d -o vmail -g vmail /var/lib/s3box /run/s3box-notify

COPY --from=build /out/ /

# the configuration comes from outside: a ConfigMap, a volume
VOLUME ["/etc/dovecot"]
EXPOSE 24 143 993

ENTRYPOINT ["/usr/bin/tini", "--"]
CMD ["/usr/local/sbin/dovecot", "-F"]
