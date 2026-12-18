# dovecot-s3box: mail storage in S3 for Dovecot 2.4, written in meta.
#
#   make                 everything below, into build/
#   make install         the modules into the Dovecot named by DOVECOT
#   make test            install, then test/run.sh and test/s3box.sh
#   make dovecot         a Dovecot from source in .deps/dovecot
#
# What comes out of it:
#
#   lib20_s3box_plugin.so    the s3box mail storage, with the s3 fs in it
#   libfs_s3.so              the s3 fs on its own, for fs_driver = s3
#   settings/lib*.so         what the config process needs to know of both
#   s3box-migrate            the database schema
#   s3box-janitor            the cleanup, for cron
#   s3box-notify             one per host, for IDLE across hosts
#
# DOVECOT is an installed Dovecot: its headers, its dovecot-config and the
# module directory the modules go into. `.deps/dovecot` is the one built from
# source for development and CI (`make dovecot`).
#
# META is the meta compiler: /opt/meta/meta as the image wxone/meta has it
# (ci/meta-image), or a checkout's. DBM is meta-db-migrate, a release
# (/opt/meta-db-migrate) or a checkout, with the meta it was built with in
# DBM_META_ROOT when that is not /opt/meta. Paths of your own go into
# config.mk, which is not committed.

-include config.mk

DOVECOT ?= $(CURDIR)/.deps/dovecot
DOVECOT_VERSION ?= 2.4.5
META ?= /opt/meta/meta
DBM ?= /opt/meta-db-migrate
DBM_META_ROOT ?=

BUILD := build
LOWERED := $(BUILD)/lowered

DOVECOT_INCLUDE ?= $(DOVECOT)/include/dovecot
MODULE_DIR ?= $(DOVECOT)/lib/dovecot
META_RUNTIME := $(shell $(META) -print-config | sed -n 's/^runtime-include=//p')
META_SOURCES := $(shell $(META) -print-config | sed -n 's/^runtime-sources=//p')
META_ARCHIVE := $(shell $(META) -print-config | sed -n 's/^runtime-archive=//p')

# the runtime: an installed meta has it as an archive built position
# independent, a checkout as sources, compiled here once
ifneq ($(strip $(META_SOURCES)),)
RUNTIME_DEP := $(BUILD)/runtime/stamp
RUNTIME_LINK := $(BUILD)/runtime/*.o
else
RUNTIME_DEP := $(META_ARCHIVE)
RUNTIME_LINK := $(META_ARCHIVE)
endif

DBM_BUILD_APP := $(firstword $(wildcard $(DBM)/build-app.sh) \
                             $(DBM)/bin/meta-migrate-build-app)

CC ?= cc
CFLAGS ?= -O2 -g
WARN := -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare \
        -Wno-missing-field-initializers
DEFS := -DHAVE_CONFIG_H
INCLUDES := -I$(DOVECOT_INCLUDE) -I$(META_RUNTIME) -Isrc
LIBS := -lcurl -lcrypto -lpthread
PLUGIN_LIBS := $(LIBS) -lpq -lssl

# written in meta: lowered first, then compiled like any C
META_UNITS := host fs-s3
PLUGIN_META_UNITS := host fs-s3 s3box-db s3box-storage s3box-sync s3box-mail \
                     s3box-save s3box-snapshot s3box-dict s3box-acl s3box-plugin
# plain C, read by Dovecot's config process as well
C_UNITS := fs-s3-settings
PLUGIN_C_UNITS := fs-s3-settings s3box-settings

DRIVER := $(BUILD)/libfs_s3.so
SETTINGS := $(BUILD)/settings/libfs_s3.so
PLUGIN := $(BUILD)/lib20_s3box_plugin.so
PLUGIN_SETTINGS := $(BUILD)/settings/libs3box.so
MIGRATE := $(BUILD)/s3box-migrate
JANITOR := $(BUILD)/s3box-janitor
NOTIFY := $(BUILD)/s3box-notify

all: $(DRIVER) $(SETTINGS) $(PLUGIN) $(PLUGIN_SETTINGS) $(MIGRATE) $(JANITOR) $(NOTIFY)

$(LOWERED)/%.c: src/%.c src/*.h $(META)
	@mkdir -p $(LOWERED)
	$(META) -s $(DEFS) -I$(DOVECOT_INCLUDE) -Isrc -emit $@ $<

$(BUILD)/meta/%.o: $(LOWERED)/%.c
	@mkdir -p $(BUILD)/meta
	$(CC) -std=gnu11 -fPIC $(CFLAGS) $(WARN) $(DEFS) $(INCLUDES) -c $< -o $@

$(BUILD)/obj/%.o: src/%.c src/*.h
	@mkdir -p $(BUILD)/obj
	$(CC) -std=gnu11 -fPIC $(CFLAGS) $(WARN) $(DEFS) $(INCLUDES) -c $< -o $@

# the runtime of a checkout, once, position independent: it goes into a
# shared object
$(BUILD)/runtime/stamp: $(META_SOURCES)
	@mkdir -p $(BUILD)/runtime
	for unit in $(META_SOURCES); do \
	  $(CC) -std=gnu11 -fPIC $(CFLAGS) -I$(META_RUNTIME) -c $$unit \
	    -o $(BUILD)/runtime/$$(basename $$unit .c).o || exit 1; \
	done
	touch $@

$(DRIVER): $(addprefix $(BUILD)/meta/,$(addsuffix .o,$(META_UNITS))) \
           $(addprefix $(BUILD)/obj/,$(addsuffix .o,$(C_UNITS))) \
           $(RUNTIME_DEP) $(BUILD)/fs.map
	$(CC) -shared -Wl,--version-script=$(BUILD)/fs.map -o $@ \
	  $(filter %.o,$^) $(RUNTIME_LINK) $(LIBS)

$(SETTINGS): $(BUILD)/obj/fs-s3-config.o $(BUILD)/obj/fs-s3-settings.o
	@mkdir -p $(BUILD)/settings
	$(CC) -shared -o $@ $^

# Each module shows Dovecot its own entry points and nothing else, so two of
# them in one process - each with its copy of the runtime - never bind to
# each other's.
$(BUILD)/plugin.map:
	@mkdir -p $(BUILD)
	printf '{ global: s3box_plugin_*; local: *; };\n' > $@

$(BUILD)/fs.map:
	@mkdir -p $(BUILD)
	printf '{ global: fs_s3_*; fs_class_s3; local: *; };\n' > $@

$(PLUGIN): $(addprefix $(BUILD)/meta/,$(addsuffix .o,$(PLUGIN_META_UNITS))) \
           $(addprefix $(BUILD)/obj/,$(addsuffix .o,$(PLUGIN_C_UNITS))) \
           $(RUNTIME_DEP) $(BUILD)/plugin.map
	$(CC) -shared -Wl,--version-script=$(BUILD)/plugin.map -o $@ \
	  $(filter %.o,$^) $(RUNTIME_LINK) $(PLUGIN_LIBS)

$(PLUGIN_SETTINGS): $(BUILD)/obj/s3box-config.o $(BUILD)/obj/s3box-settings.o
	@mkdir -p $(BUILD)/settings
	$(CC) -shared -o $@ $^

# cleanup from cron: tombstones, stray blob rows, objects without a commit
$(JANITOR): $(BUILD)/meta/s3box-janitor.o $(RUNTIME_DEP)
	$(CC) -o $@ $< $(RUNTIME_LINK) $(PLUGIN_LIBS)

# one per host: IDLE hears of other hosts' changes at once
$(NOTIFY): $(BUILD)/meta/s3box-notify.o $(RUNTIME_DEP)
	$(CC) -o $@ $< $(RUNTIME_LINK) $(PLUGIN_LIBS)

# the schema, as a program with its migrations in it: `s3box-migrate up`
# where db/database.json (or DATABASE_URL) says. META_INTERNAL empty: the
# runtime's names have to reach meta-db-migrate's drivers.
$(MIGRATE): db/main.c $(wildcard db/migrations/*.c)
	@mkdir -p $(BUILD)
	CFLAGS="-DMETA_INTERNAL=" $(if $(DBM_META_ROOT),META_ROOT=$(DBM_META_ROOT)) \
	  $(DBM_BUILD_APP) db $(CURDIR)/$@ cockroachdb

install: all
	install -d $(MODULE_DIR)/settings
	install -m 0755 $(DRIVER) $(MODULE_DIR)/libfs_s3.so
	install -m 0755 $(SETTINGS) $(MODULE_DIR)/settings/libfs_s3.so
	install -m 0755 $(PLUGIN) $(MODULE_DIR)/lib20_s3box_plugin.so
	install -m 0755 $(PLUGIN_SETTINGS) $(MODULE_DIR)/settings/libs3box.so

test: install
	test/run.sh
	test/s3box.sh

# a Dovecot for development and CI, from source, in .deps/dovecot, with the
# options the plugin is developed against
dovecot: $(CURDIR)/.deps/dovecot/sbin/dovecot

$(CURDIR)/.deps/dovecot/sbin/dovecot:
	test -d .deps/dovecot-src || for try in 1 2 3 4 5 6; do \
	  git clone -q --branch $(DOVECOT_VERSION) --depth 1 \
	    https://github.com/dovecot/core .deps/dovecot-src && break; \
	  rm -rf .deps/dovecot-src; sleep 10; \
	done; test -d .deps/dovecot-src
	cd .deps/dovecot-src && ./autogen.sh > /dev/null \
	 && ./configure -q --prefix=$(CURDIR)/.deps/dovecot --without-shared-libs \
	      --without-ldap --without-sql --without-gssapi --without-icu \
	      --without-stemmer --without-textcat --without-lua --without-solr \
	      --without-flatcurve --without-libunwind \
	 && $(MAKE) -s -j$$(nproc) > /dev/null \
	 && $(MAKE) -s install \
	      systemdsystemunitdir=$(CURDIR)/.deps/dovecot/lib/systemd > /dev/null

clean:
	rm -rf $(BUILD)

.PHONY: all install test clean dovecot
.SECONDARY:
