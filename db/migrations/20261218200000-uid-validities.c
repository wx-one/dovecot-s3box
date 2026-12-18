/**
 * The last uid_validity each user was given. A mailbox deleted and made
 * again under the same name must get a new one, or clients keep the cache
 * of the old one; the mailbox's row is gone by then, so the count is kept
 * here, apart from it.
 */
#include <db_migrate.h>

static int migrate(schema_t *db) {

  return db->createTable("uid_validities", {
    user_name: {type: "string", primaryKey: true},
    last:      {type: "bigint", notNull: true},
  });
}

DBM_MIGRATION_V2(migrate)
