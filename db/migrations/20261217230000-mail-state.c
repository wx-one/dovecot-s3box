/**
 * The state of every mailbox, which no host keeps to itself.
 *
 * A host's Dovecot index is a cache of these rows: it can be thrown away and
 * pulled again, and any number of hosts serve the same mailbox at once. What
 * a message says lives in the object store under its guid; what is true about
 * it - its uid, its flags, whether it is still there - lives here.
 *
 * - mailboxes: one per mailbox, keyed by the mailbox guid. next_uid and
 *   highest_modseq are the two counters every change goes through, so two
 *   hosts saving at once get different uids and every change gets its place
 *   in one order.
 * - messages: one per message in a mailbox. A row is not deleted when the
 *   message is expunged but marked, with the modseq of the expunge, so a host
 *   that pulls later learns of it. keywords by name, as IMAP spells them,
 *   separated by spaces - which no keyword can contain.
 * - blobs: the objects that exist. A copy is a second row pointing at the
 *   same blob; the blob goes when no message that is not expunged points at
 *   it any more.
 */
#include <db_migrate.h>

static int migrate(schema_t *db) {

  db->createTable("mailboxes", {
    id:             {type: "uuid", primaryKey: true},
    user_name:      {type: "string", notNull: true},
    name:           {type: "string", notNull: true},
    uid_validity:   {type: "bigint", notNull: true},
    next_uid:       {type: "bigint", notNull: true, defaultValue: 1},
    highest_modseq: {type: "bigint", notNull: true, defaultValue: 1},
    created_at:     {type: "bigint", notNull: true},
  });
  db->addUniqueIndex("mailboxes", "mailboxes_user_name", ["user_name", "name"]);

  db->createTable("blobs", {
    guid:       {type: "bytea", primaryKey: true},
    size:       {type: "bigint", notNull: true},
    created_at: {type: "bigint", notNull: true},
  });

  db->createTable("messages", {
    mailbox_id:  {type: "uuid", primaryKey: true,
                  foreignKey: {name: "messages_mailbox_fk", table: "mailboxes",
                               mapping: "id", rules: {onDelete: "CASCADE"}}},
    uid:         {type: "bigint", primaryKey: true},
    guid:        {type: "bytea", notNull: true},
    flags:       {type: "integer", notNull: true, defaultValue: 0},
    keywords:    {type: "string", notNull: true, defaultValue: ""},
    modseq:      {type: "bigint", notNull: true},
    expunged:    {type: "boolean", notNull: true, defaultValue: false},
    received_at: {type: "bigint", notNull: true},
    saved_at:    {type: "bigint", notNull: true},
    size:        {type: "bigint", notNull: true},
  });
  db->addIndex("messages", "messages_changes", ["mailbox_id", "modseq"]);
  return db->addIndex("messages", "messages_guid", ["guid"]);
}

DBM_MIGRATION_V2(migrate)
