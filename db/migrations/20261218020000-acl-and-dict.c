/**
 * What Dovecot keeps beside a mailbox and would otherwise keep per host.
 *
 * - acls: the ACL of a mailbox, as the lines a dovecot-acl file holds, with
 *   a version every write moves on: an update that read an older one is
 *   done again, so two hosts changing one ACL both count.
 * - dict: the s3box dict driver's keys. owner is the user for priv/ keys
 *   and empty for shared/ ones; IMAP METADATA, the ACL sharing map and
 *   anything else configured with `dict s3box` lives here.
 */
#include <db_migrate.h>

static int migrate(schema_t *db) {

  db->createTable("acls", {
    user_name: {type: "string", primaryKey: true},
    name:      {type: "string", primaryKey: true},
    content:   {type: "string", notNull: true, defaultValue: ""},
    version:   {type: "bigint", notNull: true, defaultValue: 1},
  });

  return db->createTable("dict", {
    owner: {type: "string", primaryKey: true},
    key:   {type: "string", primaryKey: true},
    value: {type: "string", notNull: true},
  });
}

DBM_MIGRATION_V2(migrate)
