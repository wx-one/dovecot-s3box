/**
 * Subscriptions, which Dovecot keeps in a file beside the index - one per
 * host, then, unless they live here. The file stays as the local copy.
 */
#include <db_migrate.h>

static int migrate(schema_t *db) {

  return db->createTable("subscriptions", {
    user_name: {type: "string", primaryKey: true},
    name:      {type: "string", primaryKey: true},
  });
}

DBM_MIGRATION_V2(migrate)
