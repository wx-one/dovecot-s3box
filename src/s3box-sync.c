/**
 * Keeping the index a true copy of the database. See s3box-storage.h.
 *
 * A sync is two halves under one index sync lock:
 *
 *   push  what this host's clients changed since the last sync - the
 *         records mail_index_sync_next hands out: flags added and removed,
 *         keywords, expunges - goes to the database as one transaction, as
 *         deltas, so that two hosts changing the same message both count.
 *   pull  every row whose modseq is past the one this index last saw comes
 *         back: new messages are appended under the uid the database gave
 *         them, changed ones take the database's flags, expunged ones go.
 *
 * Every change in the database moves the mailbox's highest_modseq on, inside
 * the transaction that makes it, so the changes have one order and a pull
 * after modseq N sees all of them past N and none twice.
 *
 * An index that does not know its mailbox - new, lost, from a mailbox of the
 * same name that was deleted, or of another uid_validity - is rebuilt: reset
 * and filled from the database, flags and keywords and all. That is the
 * whole of crash recovery.
 */
#include "lib.h"
#include "array.h"
#include "seq-range-array.h"
#include "ioloop.h"
#include "str.h"
#include "mail-index-modseq.h"
#include "mailbox-recent-flags.h"
#include "index-sync-private.h"

#include <stdlib.h>

#include "mailbox-watch.h"
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "s3box-storage.h"

static uint64_t column(PGresult *rows, int row, int at) {
  return strtoull(PQgetvalue(rows, row, at), NULL, 10);
}

static void read_header(struct s3box_mailbox *mbox,
                        struct mail_index_view *view,
                        struct s3box_index_header *hdr) {

  const void *data;
  size_t size;

  i_zero(hdr);
  mail_index_get_header_ext(view, mbox->hdr_ext_id, &data, &size);

  if (data != NULL && size > 0)
    memcpy(hdr, data, I_MIN(size, sizeof(*hdr)));
}

static void write_header(struct s3box_mailbox *mbox,
                         struct mail_index_transaction *trans,
                         uint64_t last_modseq) {

  struct s3box_index_header hdr;

  i_zero(&hdr);
  memcpy(hdr.mailbox_id, mbox->mailbox_id, sizeof(hdr.mailbox_id));
  hdr.last_modseq = last_modseq;
  mail_index_update_header_ext(trans, mbox->hdr_ext_id, 0, &hdr, sizeof hdr);
}

/** The keywords of a row, as the index wants them. */
static struct mail_keywords *keywords_of(struct mailbox *box,
                                         const char *text) {

  const char *const *names = t_strsplit_spaces(text, " ");
  return mail_index_keywords_create(box->index, names);
}

/** Whether a message's keywords in the index are the row's already. */
static bool same_keywords(struct mailbox *box, struct mail_index_view *view,
                          uint32_t seq, const char *text) {

  const ARRAY_TYPE(keywords) *all = mail_index_get_keywords(box->index);
  const char *const *names = t_strsplit_spaces(text, " ");
  ARRAY_TYPE(keyword_indexes) have;
  unsigned int idx;

  t_array_init(&have, 8);
  mail_index_lookup_keywords(view, seq, &have);

  if (array_count(&have) != str_array_length(names))
    return FALSE;

  array_foreach_elem(&have, idx) {
    const char *name = array_idx_elem(all, idx);
    if (!str_array_find(names, name))
      return FALSE;
  }

  return TRUE;
}

/** A row as a message of the index, at seq: everything the database says. */
static void apply_row(struct s3box_mailbox *mbox,
                      struct mail_index_transaction *trans,
                      struct mail_index_view *view, uint32_t seq,
                      PGresult *rows, int row, bool fresh) {

  struct mailbox *box = &mbox->box;
  enum mail_flags flags =
      (enum mail_flags)column(rows, row, S3BOX_ROW_FLAGS) &
      MAIL_FLAGS_NONRECENT;
  const char *keywords = PQgetvalue(rows, row, S3BOX_ROW_KEYWORDS);
  uint64_t modseq = column(rows, row, S3BOX_ROW_MODSEQ);

  if (fresh) {

    struct s3box_index_record rec;

    i_zero(&rec);
    (void)guid_128_from_string(PQgetvalue(rows, row, S3BOX_ROW_GUID),
                               rec.guid);
    rec.size = column(rows, row, S3BOX_ROW_SIZE);
    rec.received_date = (uint32_t)column(rows, row, S3BOX_ROW_RECEIVED);
    rec.save_date = (uint32_t)column(rows, row, S3BOX_ROW_SAVED);
    mail_index_update_ext(trans, seq, mbox->rec_ext_id, &rec, NULL);
  }

  if (fresh) {
    mail_index_update_flags(trans, seq, MODIFY_REPLACE, flags);
  } else {
    const struct mail_index_record *have = mail_index_lookup(view, seq);

    if ((have->flags & MAIL_FLAGS_NONRECENT) != flags)
      mail_index_update_flags(trans, seq, MODIFY_REPLACE, flags);
  }

  if (fresh ? keywords[0] != '\0'
            : !same_keywords(box, view, seq, keywords)) {
    struct mail_keywords *kw = keywords_of(box, keywords);
    mail_index_update_keywords(trans, seq, MODIFY_REPLACE, kw);
    mail_index_keywords_unref(&kw);
  }

  mail_index_update_modseq(trans, seq, modseq);
}

/**
 * The index made again from the database: reset, every message that is not
 * expunged appended under its uid. Local changes not pushed yet are lost -
 * which is why this runs only for an index that is not this mailbox's.
 */
static int s3box_rebuild(struct s3box_mailbox *mbox) {

  struct mailbox *box = &mbox->box;
  struct mail_index_view *view;
  struct mail_index_transaction *trans;
  s3boxDbMailbox_t mailbox;
  s3boxDbError_t error;
  PGresult *rows;
  uint32_t uid_validity, next_uid, last_uid = 0;
  unsigned int rebuilt = 0;
  int ret;

  ret = s3boxDbPull(mbox->id_text, 0, &mailbox, &rows, &error);

  if (ret < 0) {
    s3box_set_db_error(box->storage, "reading the mailbox", &error);
    return -1;
  }

  if (ret == 0) {
    mail_storage_set_error(box->storage, MAIL_ERROR_NOTFOUND,
                           T_MAIL_ERR_MAILBOX_NOT_FOUND(box->vname));
    return -1;
  }

  /* emptied first, on its own: a reset takes the modseqs with it, and they
     have to be on again before anything carries one */
  view = mail_index_view_open(box->index);
  trans = mail_index_transaction_begin(view,
                                       MAIL_INDEX_TRANSACTION_FLAG_EXTERNAL);
  mail_index_reset(trans);
  ret = mail_index_transaction_commit(&trans);
  mail_index_view_close(&view);

  if (ret < 0) {
    PQclear(rows);
    mailbox_set_index_error(box);
    return -1;
  }

  mail_index_modseq_enable(box->index);

  view = mail_index_view_open(box->index);
  trans = mail_index_transaction_begin(view,
                                       MAIL_INDEX_TRANSACTION_FLAG_EXTERNAL);

  uid_validity = mailbox.uidValidity;
  mail_index_update_header(trans,
                           offsetof(struct mail_index_header, uid_validity),
                           &uid_validity, sizeof uid_validity, TRUE);

  rebuilt = (unsigned int)PQntuples(rows);

  for (int row = 0; row < PQntuples(rows); ++row) T_BEGIN {

    uint32_t uid = (uint32_t)column(rows, row, S3BOX_ROW_UID);
    uint32_t seq;

    mail_index_append(trans, uid, &seq);
    apply_row(mbox, trans, view, seq, rows, row, TRUE);
    last_uid = uid;
  } T_END;

  PQclear(rows);

  next_uid = I_MAX(mailbox.nextUid, last_uid + 1);
  mail_index_update_header(trans, offsetof(struct mail_index_header, next_uid),
                           &next_uid, sizeof next_uid, FALSE);
  write_header(mbox, trans, mailbox.highestModseq);
  mail_index_update_highest_modseq(trans, mailbox.highestModseq);

  ret = mail_index_transaction_commit(&trans);
  mail_index_view_close(&view);

  if (ret < 0) {
    mailbox_set_index_error(box);
    return -1;
  }

  mbox->rebuilt = rebuilt;
  mbox->from_snapshot = FALSE;
  mbox->lift_pending = TRUE;
  mbox->pulled = 0;

  e_debug(event_create_passthrough(box->event)
              ->set_name("s3box_index_rebuilt")
              ->add_int("messages", rebuilt)
              ->event(),
          "s3box: index rebuilt from the database (%u messages)", rebuilt);
  return 0;
}

/** Whether the index is a copy of this mailbox at all. */
static bool index_is_ours(struct s3box_mailbox *mbox) {

  struct mail_index_view *view = mail_index_view_open(mbox->box.index);
  struct s3box_index_header hdr;
  bool ours;

  read_header(mbox, view, &hdr);
  ours = memcmp(hdr.mailbox_id, mbox->mailbox_id, sizeof hdr.mailbox_id) == 0;
  mail_index_view_close(&view);
  return ours;
}

/* ---------------------------------------------------------------- push */

struct s3box_lift {
  uint32_t uid;
  uint64_t modseq;
};
ARRAY_DEFINE_TYPE(s3box_lift, struct s3box_lift);

/**
 * The index's modseqs made the database's, after a sync committed.
 *
 * The sync's own transaction counts modseqs of the index's: its expunges
 * are written after its modseq updates and count one more each. A second
 * transaction with nothing in it but modseq updates counts nothing, and as
 * the database is ahead of the index by S3BOX_MODSEQ_STEP, every message
 * and the mailbox end on the database's value exactly.
 */
static int settle(struct s3box_mailbox *mbox,
                  const ARRAY_TYPE(s3box_lift) *lifts, uint64_t highest) {

  struct mail_index_view *view = mail_index_view_open(mbox->box.index);
  struct mail_index_transaction *trans = mail_index_transaction_begin(
      view, MAIL_INDEX_TRANSACTION_FLAG_EXTERNAL);
  const struct s3box_lift *lift;
  uint32_t seq;
  int ret;

  array_foreach(lifts, lift)
    if (mail_index_lookup_seq(view, lift->uid, &seq))
      mail_index_update_modseq(trans, seq, lift->modseq);

  mail_index_update_highest_modseq(trans, highest);

  ret = mail_index_transaction_commit(&trans);
  mail_index_view_close(&view);

  if (ret < 0) {
    mailbox_set_index_error(&mbox->box);
    return -1;
  }

  return 0;
}

typedef struct {
  ARRAY(s3boxDbChange_t) changes;
  ARRAY_TYPE(uint32_t) expunged_uids;
  ARRAY_TYPE(s3box_lift) lifts; /* the database's modseqs, to settle on */
} pending_t;

/**
 * One change per message the index has in the record's range: the database
 * looks each up by its key, where a range would have it read from the
 * range's start to the end of the mailbox.
 */
static void push_each(pending_t *pending, struct mail_index_view *view,
                      const struct mail_index_sync_rec *rec,
                      const s3boxDbChange_t *template) {

  uint32_t seq1, seq2;

  if (!mail_index_lookup_seq_range(view, rec->uid1, rec->uid2, &seq1, &seq2))
    return;

  for (uint32_t seq = seq1; seq <= seq2; seq++) {
    s3boxDbChange_t change = *template;
    mail_index_lookup_uid(view, seq, &change.uid1);
    change.uid2 = change.uid1;
    array_push_back(&pending->changes, &change);
  }
}

static void collect(struct s3box_mailbox *mbox, pending_t *pending,
                    struct mail_index_view *view,
                    struct mail_index_transaction *trans,
                    const struct mail_index_sync_rec *rec) {

  s3boxDbChange_t change;
  uint32_t seq1, seq2;

  i_zero(&change);

  switch (rec->type) {

  case MAIL_INDEX_SYNC_TYPE_EXPUNGE:
    change.kind = S3BOX_CHANGE_EXPUNGE;

    if (mail_index_lookup_seq_range(view, rec->uid1, rec->uid2, &seq1,
                                    &seq2)) {
      for (uint32_t seq = seq1; seq <= seq2; seq++) {
        uint32_t uid;
        if (mail_index_transaction_is_expunged(trans, seq))
          continue;
        mail_index_lookup_uid(view, seq, &uid);
        mail_index_expunge(trans, seq);
        array_push_back(&pending->expunged_uids, &uid);
        change.uid1 = change.uid2 = uid;
        array_push_back(&pending->changes, &change);
      }
    }
    break;

  case MAIL_INDEX_SYNC_TYPE_FLAGS:
    change.kind = S3BOX_CHANGE_FLAGS;
    change.addFlags = rec->add_flags & MAIL_FLAGS_NONRECENT;
    change.removeFlags = rec->remove_flags & MAIL_FLAGS_NONRECENT;
    if (change.addFlags != 0 || change.removeFlags != 0)
      push_each(pending, view, rec, &change);
    break;

  case MAIL_INDEX_SYNC_TYPE_KEYWORD_ADD:
  case MAIL_INDEX_SYNC_TYPE_KEYWORD_REMOVE:
    change.kind = rec->type == MAIL_INDEX_SYNC_TYPE_KEYWORD_ADD
                      ? S3BOX_CHANGE_KEYWORD_ADD
                      : S3BOX_CHANGE_KEYWORD_REMOVE;
    change.keyword =
        array_idx_elem(mail_index_get_keywords(mbox->box.index),
                       rec->keyword_idx);
    push_each(pending, view, rec, &change);
    break;
  }
}

/* ----------------------------------------------------------------- sync */

/**
 * One sync. 1 done, 0 when the index turned out to need a rebuild (nothing
 * of the index changed then; the database may have the push), -1 on error.
 */
static int sync_once(struct s3box_mailbox *mbox) {

  struct mailbox *box = &mbox->box;
  struct mail_index_sync_ctx *sync_ctx;
  struct mail_index_view *view;
  struct mail_index_transaction *trans;
  struct mail_index_sync_rec rec;
  const struct mail_index_header *ihdr;
  struct s3box_index_header hdr;
  s3boxDbMailbox_t mailbox;
  s3boxDbError_t error;
  PGresult *rows = NULL, *purged = NULL;
  pending_t pending;
  uint32_t seq1, seq2, last_appended = 0, uid, first_recent_uid;
  bool needs_rebuild = FALSE, changed_highest = FALSE, whole = FALSE;
  int ret;

  ret = index_storage_expunged_sync_begin(
      box, &sync_ctx, &view, &trans,
      index_storage_get_sync_flags(box) |
          MAIL_INDEX_SYNC_FLAG_AVOID_FLAG_UPDATES);

  if (ret <= 0)
    return ret < 0 ? -1 : 1;

  ihdr = mail_index_get_header(view);
  read_header(mbox, view, &hdr);
  first_recent_uid = I_MAX(ihdr->first_recent_uid, 1);

  /* push */
  i_array_init(&pending.changes, 16);
  i_array_init(&pending.expunged_uids, 16);
  i_array_init(&pending.lifts, 16);

  while (mail_index_sync_next(sync_ctx, &rec))
    collect(mbox, &pending, view, trans, &rec);

  if (array_count(&pending.changes) > 0 &&
      s3boxDbPush(mbox->id_text, array_front(&pending.changes),
                  array_count(&pending.changes), &purged, &error) < 0) {
    s3box_set_db_error(box->storage, "saving changes", &error);
    goto failed;
  }

  /* pull */
  ret = s3boxDbPull(mbox->id_text, hdr.last_modseq, &mailbox, &rows, &error);

  if (ret < 0) {
    s3box_set_db_error(box->storage, "reading changes", &error);
    goto failed;
  }

  if (ret == 0) {
    mail_storage_set_error(box->storage, MAIL_ERROR_NOTFOUND,
                           T_MAIL_ERR_MAILBOX_NOT_FOUND(box->vname));
    goto failed;
  }

  /* the janitor removed tombstones this index never saw: every row, and
     whatever the index has that is not among them was expunged */
  if (hdr.last_modseq < mailbox.purgedModseq) {

    PQclear(rows);
    rows = NULL;
    whole = TRUE;

    if (s3boxDbPull(mbox->id_text, 0, &mailbox, &rows, &error) <= 0) {
      s3box_set_db_error(box->storage, "reading the mailbox", &error);
      goto failed;
    }
  }

  /* a uid_validity of its own: these uids mean other messages now */
  if (ihdr->uid_validity != mailbox.uidValidity) {
    needs_rebuild = TRUE;
    goto rollback;
  }

  mbox->pulled += (unsigned int)PQntuples(rows);

  for (int row = 0; row < PQntuples(rows) && !needs_rebuild; ++row) T_BEGIN {

    uint32_t seq;
    bool gone = PQgetvalue(rows, row, S3BOX_ROW_EXPUNGED)[0] == 't';

    uid = (uint32_t)column(rows, row, S3BOX_ROW_UID);

    if (mail_index_lookup_seq(view, uid, &seq)) {

      if (gone) {
        if (!mail_index_transaction_is_expunged(trans, seq)) {
          mail_index_expunge(trans, seq);
          array_push_back(&pending.expunged_uids, &uid);
        }
      } else if (!mail_index_transaction_is_expunged(trans, seq)) {
        apply_row(mbox, trans, view, seq, rows, row, FALSE);
        {
          struct s3box_lift lift = {
              uid, column(rows, row, S3BOX_ROW_MODSEQ)};
          array_push_back(&pending.lifts, &lift);
        }
      }

    } else if (!gone) {

      if (uid >= ihdr->next_uid && uid > last_appended) {
        mail_index_append(trans, uid, &seq);
        apply_row(mbox, trans, view, seq, rows, row, TRUE);
        {
          struct s3box_lift lift = {
              uid, column(rows, row, S3BOX_ROW_MODSEQ)};
          array_push_back(&pending.lifts, &lift);
        }
        last_appended = uid;
      } else {
        /* a message this index should have had and has not */
        needs_rebuild = TRUE;
      }
    }
  } T_END;

  if (needs_rebuild)
    goto rollback;

  if (whole) {

    ARRAY_TYPE(seq_range) live;
    uint32_t count = mail_index_view_get_messages_count(view);

    t_array_init(&live, 64);
    for (int row = 0; row < PQntuples(rows); ++row)
      if (PQgetvalue(rows, row, S3BOX_ROW_EXPUNGED)[0] != 't')
        seq_range_array_add(&live,
                            (uint32_t)column(rows, row, S3BOX_ROW_UID));

    for (uint32_t seq = 1; seq <= count; seq++) {
      mail_index_lookup_uid(view, seq, &uid);
      if (!seq_range_exists(&live, uid) &&
          !mail_index_transaction_is_expunged(trans, seq)) {
        mail_index_expunge(trans, seq);
        array_push_back(&pending.expunged_uids, &uid);
      }
    }
  }

  if (mailbox.nextUid > ihdr->next_uid && mailbox.nextUid > last_appended) {
    uint32_t next_uid = mailbox.nextUid;
    mail_index_update_header(trans,
                             offsetof(struct mail_index_header, next_uid),
                             &next_uid, sizeof next_uid, FALSE);
  }

  /* \Recent: what came in past first_recent_uid, the rows just pulled
     among them - so after the appends, on the view with them (as maildir).
     A session that drops recent moves first_recent_uid on at the commit. */
  {
    struct mail_index_view *updated =
        mail_index_transaction_open_updated_view(trans);

    if (mail_index_lookup_seq_range(updated, first_recent_uid, (uint32_t)-1,
                                    &seq1, &seq2))
      mailbox_recent_flags_set_seqs(box, updated, seq1, seq2);
    mail_index_view_close(&updated);
  }

  changed_highest = mailbox.highestModseq != hdr.last_modseq;

  if (changed_highest) {
    write_header(mbox, trans, mailbox.highestModseq);
    mail_index_update_highest_modseq(trans, mailbox.highestModseq);
  }

  PQclear(rows);
  rows = NULL;

  mail_index_view_ref(view);

  if (mail_index_sync_commit(&sync_ctx) < 0) {
    mailbox_set_index_error(box);
    mail_index_view_close(&view);
    index_storage_expunging_deinit(box);
    array_free(&pending.changes);
    array_free(&pending.expunged_uids);
  array_free(&pending.lifts);
    s3box_delete_blobs(mbox->storage, purged);
    return -1;
  }

  /* what plugins hear of: fts, lazy_expunge, notify */
  box->tmp_sync_view = view;
  array_foreach_elem(&pending.expunged_uids, uid)
      mailbox_sync_notify(box, uid, MAILBOX_SYNC_TYPE_EXPUNGE);
  mailbox_sync_notify(box, 0, 0);
  box->tmp_sync_view = NULL;
  mail_index_view_close(&view);

  index_storage_expunging_deinit(box);

  ret = array_count(&pending.lifts) > 0 || changed_highest
            ? settle(mbox, &pending.lifts, mailbox.highestModseq)
            : 0;

  array_free(&pending.changes);
  array_free(&pending.expunged_uids);
  array_free(&pending.lifts);

  /* the rows are gone and committed; the objects now */
  s3box_delete_blobs(mbox->storage, purged);
  return ret < 0 ? -1 : 1;

rollback:
  if (rows != NULL)
    PQclear(rows);
  mail_index_sync_rollback(&sync_ctx);
  index_storage_expunging_deinit(box);
  array_free(&pending.changes);
  array_free(&pending.expunged_uids);
  array_free(&pending.lifts);
  s3box_delete_blobs(mbox->storage, purged);
  return 0;

failed:
  if (rows != NULL)
    PQclear(rows);
  mail_index_sync_rollback(&sync_ctx);
  index_storage_expunging_deinit(box);
  array_free(&pending.changes);
  array_free(&pending.expunged_uids);
  array_free(&pending.lifts);
  s3box_delete_blobs(mbox->storage, purged);
  return -1;
}

/**
 * An index whose own modseq count is past the database's - which only a
 * rebuilt one can be - takes the database with it, so the two meet again.
 */
static int catch_up(struct s3box_mailbox *mbox) {

  struct mail_index_view *view = mail_index_view_open(mbox->box.index);
  struct s3box_index_header hdr;
  uint64_t local = mail_index_modseq_get_highest(view);
  s3boxDbError_t error;

  read_header(mbox, view, &hdr);
  mail_index_view_close(&view);

  if (local <= hdr.last_modseq)
    return 1;

  if (s3boxDbLift(mbox->id_text, local, &error) < 0) {
    s3box_set_db_error(mbox->box.storage, "lifting modseqs", &error);
    return -1;
  }

  return sync_once(mbox);
}

/**
 * A rebuild under the index's lock. Two sessions of one host that open a
 * mailbox new to the host both find an index that is not its own; the reset
 * of the second replaced the transaction log under the first, whose index
 * was then broken. Now the second waits, and finds the index the first made.
 */
static int rebuild_locked(struct s3box_mailbox *mbox, bool always) {

  struct mail_index *index = mbox->box.index;
  int ret;

  if (mail_index_lock_sync(index, "s3box rebuild") < 0) {
    mailbox_set_index_error(&mbox->box);
    return -1;
  }

  if (!always && mail_index_refresh(index) == 0 && index_is_ours(mbox))
    ret = 0;
  else
    ret = s3box_rebuild(mbox);

  mail_index_unlock(index, "s3box rebuild");
  return ret;
}

int s3box_sync(struct s3box_mailbox *mbox, bool full) {

  int ret;

  mbox->rebuilt = 0;

  if ((full || !index_is_ours(mbox)) && rebuild_locked(mbox, full) < 0)
    return -1;

  ret = sync_once(mbox);

  if (ret == 0) {
    /* the index had drifted; the push it held is in the database already */
    if (rebuild_locked(mbox, TRUE) < 0)
      return -1;
    ret = sync_once(mbox);
  }

  if (ret == 0) {
    mailbox_set_critical(&mbox->box,
                         "s3box: the index keeps disagreeing with the "
                         "database after a rebuild");
    return -1;
  }

  /* only an index just rebuilt or from a snapshot. Past the database's
     count is otherwise what any session's STORE leaves until its sync: a
     lift after every sync rewrote every row of the mailbox on every change,
     and every other host then pulled them all again */
  if (ret > 0 && mbox->lift_pending) {
    mbox->lift_pending = FALSE;
    ret = catch_up(mbox);
  }

  if (ret > 0)
    s3box_snapshot_consider(mbox, mbox->rebuilt > 0, mbox->rebuilt);

  return ret < 0 ? -1 : 0;
}

struct mailbox_sync_context *
s3box_storage_sync_init(struct mailbox *box, enum mailbox_sync_flags flags) {

  struct s3box_mailbox *mbox = S3BOX_MAILBOX(box);
  int ret = 0;

  /* after a delivery lib-lda syncs FAST to find the new message, only to
     copy it on to the next recipient - which works as well, if slower,
     without it. Not worth loading a mailbox the host has not seen. */
  bool skip = s3box_save_only(box) &&
              (flags & MAILBOX_SYNC_FLAG_FAST) != 0 &&
              (flags & MAILBOX_SYNC_FLAG_FORCE_RESYNC) == 0;

  if (!skip && index_mailbox_want_full_sync(box, flags))
    ret = s3box_sync(mbox, (flags & MAILBOX_SYNC_FLAG_FORCE_RESYNC) != 0);

  return index_mailbox_sync_init(box, flags, ret < 0);
}

/* --------------------------------------------------------------- notify */

/* the local s3box-notify's socket, and this process's end of it */
static struct sockaddr_un notify_peer;
static bool notify_peer_set;
static int notify_fd = -1;

/**
 * A mailbox changed: s3box-notify on this host hears of it, touches the
 * file of the mailbox here and sends it on to every other host. One
 * datagram, not waited for: when it is lost - s3box-notify not running, its
 * queue full - the hosts find out from their own polling a little later.
 */
static void notify_changed(const char *id) {

  char packet[64];
  int length;

  if (!notify_peer_set)
    return;

  if (notify_fd < 0) {
    notify_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (notify_fd < 0)
      return;
  }

  length = i_snprintf(packet, sizeof packet, "S3N1 %s", id) < 0
               ? -1
               : (int)strlen(packet);
  if (length > 0)
    (void)sendto(notify_fd, packet, (size_t)length, MSG_DONTWAIT,
                 (const struct sockaddr *)&notify_peer, sizeof notify_peer);
}

void s3box_notify_init(const char *dir) {

  const char *path = t_strconcat(dir, "/" S3BOX_NOTIFY_SOCKET, NULL);

  if (notify_peer_set || strlen(path) >= sizeof notify_peer.sun_path)
    return;

  i_zero(&notify_peer);
  notify_peer.sun_family = AF_UNIX;
  memcpy(notify_peer.sun_path, path, strlen(path));
  notify_peer_set = TRUE;
  s3boxDbOnChange(notify_changed);
}

void s3box_notify_deinit(void) {

  if (notify_fd >= 0)
    i_close_fd(&notify_fd);
  notify_peer_set = FALSE;
  s3boxDbOnChange(NULL);
}

static void notify_check(struct s3box_mailbox *mbox) {

  struct mailbox *box = &mbox->box;
  s3boxDbMailbox_t mailbox;
  s3boxDbError_t error;

  if (s3boxDbMailboxById(mbox->id_text, &mailbox, &error) <= 0)
    return;

  if (mailbox.highestModseq != mbox->notify_seen) {
    mbox->notify_seen = mailbox.highestModseq;
    if (box->notify_callback != NULL)
      box->notify_callback(box, box->notify_context);
  }
}

/**
 * The file s3box-notify touches when this mailbox changes, made if it is not
 * there yet. NULL without s3box_notify_dir, or when it cannot be made.
 */
static const char *notify_file(struct s3box_mailbox *mbox) {

  const char *path;
  int fd;

  if (mbox->storage->notify_dir == NULL)
    return NULL;

  path = t_strdup_printf("%s/%s", mbox->storage->notify_dir, mbox->id_text);
  fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0666);

  if (fd < 0) {
    e_error(mbox->box.event, "s3box: open(%s) failed, IDLE asks the "
            "database instead: %m", path);
    return NULL;
  }

  i_close_fd(&fd);
  return path;
}

/**
 * IDLE. With s3box-notify (s3box_notify_dir), a change on any host touches
 * a file this process watches, and it hears of it at once; the database is
 * still asked once a minute, in case s3box-notify is not running. Without,
 * it is asked every few seconds - one read of one row by its key.
 */
void s3box_notify_changes(struct mailbox *box) {

  struct s3box_mailbox *mbox = S3BOX_MAILBOX(box);
  struct mail_index_view *view;
  struct s3box_index_header hdr;
  const char *path;

  if (box->notify_callback == NULL) {
    timeout_remove(&mbox->notify_to);
    mailbox_watch_remove_all(box);
    return;
  }

  if (mbox->notify_to != NULL)
    return;

  view = mail_index_view_open(box->index);
  read_header(mbox, view, &hdr);
  mail_index_view_close(&view);

  mbox->notify_seen = hdr.last_modseq;

  T_BEGIN {
    path = notify_file(mbox);
    if (path != NULL)
      mailbox_watch_add(box, path);
  } T_END;

  mbox->notify_to = timeout_add(mbox->storage->notify_dir != NULL &&
                                        box->notify_files != NULL
                                    ? S3BOX_NOTIFY_BACKUP_MSECS
                                    : S3BOX_NOTIFY_MSECS,
                                notify_check, mbox);
}
