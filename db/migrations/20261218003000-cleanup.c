/**
 * What the janitor needs to clean up after expunges.
 *
 * - messages.expunged_at: when a row became a tombstone. Tombstones are how
 *   a host that pulls later learns of an expunge; they are kept for a while
 *   and then removed.
 * - mailboxes.purged_modseq: the highest modseq of a tombstone removed from
 *   the mailbox. An index that last pulled before it may have missed an
 *   expunge and compares itself whole against the rows instead.
 */
#include <db_migrate.h>

static int migrate(schema_t *db) {

  db->addColumn("messages", "expunged_at", {type: "bigint"});
  db->addColumn("mailboxes", "purged_modseq",
                {type: "bigint", notNull: true, defaultValue: 0});
  db->addIndex("messages", "messages_tombstones", ["expunged", "expunged_at"]);
  return 0;
}

DBM_MIGRATION_V2(migrate)
