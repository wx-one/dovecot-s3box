/**
 * The s3box plugin: `mail_plugins { s3box = yes }` and `mail_driver = s3box`.
 *
 * It registers the storage and, because the storage keeps its messages in S3
 * through lib-fs, the s3 fs driver as well - one module, one copy of the
 * meta runtime in the process - and `dict s3box`, a dict in its database.
 *
 * Before every listing, the local mailbox directories are made to match the
 * database: mailboxes another host created get their local copy, and local
 * ones the database no longer has are dropped. Subscriptions the same way:
 * they are rows, and the subscriptions file is this host's copy of them. A mailbox is found by name
 * as soon as it is in the database, listed or not.
 */
#include "lib.h"
#include "time-util.h"
#include "module-dir.h"
#include "mail-storage-hooks.h"
#include "mailbox-list-private.h"
#include "mailbox-list-iter.h"
#include "fs-api-private.h"
#include "dict.h"

#include <errno.h>
#include <sys/stat.h>

#include "s3box-storage.h"

extern const struct fs fs_class_s3;
extern struct dict dict_driver_s3box;

const char *s3box_plugin_version = DOVECOT_ABI_VERSION;

void s3box_plugin_init(struct module *module);
void s3box_plugin_deinit(void);

int s3box_reconcile(struct mail_namespace *ns) {

  struct mail_storage *storage = mail_namespace_get_default_storage(ns);
  struct s3box_storage *s3 = S3BOX_STORAGE(storage);
  struct mailbox_list_iterate_context *iter;
  const struct mailbox_info *info;
  s3boxDbError_t error;
  PGresult *rows;
  int ret = 0;

  rows = s3boxDbMailboxes(s3box_owner(ns), &error);

  if (rows == NULL) {
    e_error(ns->user->event, "s3box: listing mailboxes: %s", error.why);
    return -1;
  }

  /* in the database, not here: made here, as the database has it */
  for (int row = 0; row < PQntuples(rows); ++row) T_BEGIN {

    const char *name = PQgetvalue(rows, row, 1);
    const char *vname = mailbox_list_get_vname(ns->list, name);
    /* a local copy, not a change: the ACLs are for what users do */
    struct mailbox *box =
        mailbox_alloc(ns->list, vname, MAILBOX_FLAG_IGNORE_ACLS);
    const char *path;
    struct stat st;

    if (mailbox_get_path_to(box, MAILBOX_LIST_PATH_TYPE_MAILBOX, &path) > 0 &&
        stat(path, &st) < 0 && errno == ENOENT) {
      s3->adopting = TRUE;
      if (mailbox_create(box, NULL, FALSE) < 0) {
        e_error(ns->user->event, "s3box: making %s here: %s", vname,
                mailbox_get_last_internal_error(box, NULL));
        ret = -1;
      }
      s3->adopting = FALSE;
    }

    mailbox_free(&box);
  } T_END;

  /* here, not in the database: deleted on another host */
  iter = mailbox_list_iter_init(ns->list, "*",
                                MAILBOX_LIST_ITER_RAW_LIST |
                                    MAILBOX_LIST_ITER_NO_AUTO_BOXES |
                                    MAILBOX_LIST_ITER_RETURN_NO_FLAGS);

  while ((info = mailbox_list_iter_next(iter)) != NULL) T_BEGIN {

    const char *name = mailbox_list_get_storage_name(ns->list, info->vname);
    bool known = FALSE;

    /* never INBOX: it is made when it is first opened, its row with it -
       another session may be making it this moment, and IMAP cannot delete
       it anyway. Dropping it under that session broke its index. */
    if ((info->flags & (MAILBOX_NOSELECT | MAILBOX_NONEXISTENT)) == 0 &&
        !((ns->flags & NAMESPACE_FLAG_INBOX_USER) != 0 &&
          strcmp(name, "INBOX") == 0)) {

      for (int row = 0; row < PQntuples(rows) && !known; ++row)
        known = strcmp(PQgetvalue(rows, row, 1), name) == 0;

      if (!known && ns->list->v.delete_mailbox(ns->list, name) < 0) {
        e_error(ns->user->event, "s3box: dropping the local copy of %s: %s",
                info->vname, mailbox_list_get_last_internal_error(ns->list,
                                                                  NULL));
        ret = -1;
      }
    }
  } T_END;

  if (mailbox_list_iter_deinit(&iter) < 0)
    ret = -1;

  PQclear(rows);
  return ret;
}

/* ------------------------------------------------------------- listing */

struct s3box_list {
  union mailbox_list_module_context module_ctx;
  bool reconciling;
};

#define S3BOX_LIST_CONTEXT(obj) \
  MODULE_CONTEXT_REQUIRE(obj, s3box_list_module)
static MODULE_CONTEXT_DEFINE_INIT(s3box_list_module,
                                  &mailbox_list_module_register);

/**
 * A subscription's key: the name, and for someone else's mailbox the owner
 * before it between two \x01, which no mailbox name holds - Bob's own Team
 * and Alice's that Bob sees are two subscriptions.
 */
static const char *subscription_key(struct mailbox_list *list,
                                    const char *name) {

  if (list->ns->owner == NULL || list->ns->owner == list->ns->user)
    return name;
  return t_strdup_printf("\x01%s\x01%s", list->ns->owner->username, name);
}

/** The name a key is for in this namespace, NULL when it is another's. */
static const char *subscription_name(struct mailbox_list *list,
                                     const char *key) {

  const char *prefix;

  if (list->ns->owner == NULL || list->ns->owner == list->ns->user)
    return key[0] == '\x01' ? NULL : key;

  prefix = t_strdup_printf("\x01%s\x01", list->ns->owner->username);
  return str_begins_with(key, prefix) ? key + strlen(prefix) : NULL;
}

/**
 * The local subscriptions file made the database's: Dovecot reads it for
 * LSUB and LIST (SUBSCRIBED), and only this host writes it.
 */
static void reconcile_subscriptions(struct mailbox_list *list,
                                    struct s3box_list *slist) {

  struct mailbox_list_iterate_context *iter;
  const struct mailbox_info *info;
  ARRAY_TYPE(const_string) local, remote;
  s3boxDbError_t error;
  PGresult *rows;
  const char *name;
  bool changed = FALSE;

  rows = s3boxDbSubscriptions(list->ns->user->username, &error);
  t_array_init(&remote, 16);

  if (rows == NULL) {
    e_error(list->ns->user->event, "s3box: listing subscriptions: %s",
            error.why);
    return;
  }

  for (int row = 0; row < PQntuples(rows); ++row) {
    name = subscription_name(list, PQgetvalue(rows, row, 0));
    if (name != NULL) {
      name = t_strdup(name);
      array_push_back(&remote, &name);
    }
  }
  PQclear(rows);

  t_array_init(&local, 16);
  iter = mailbox_list_iter_init(list, "*",
                                MAILBOX_LIST_ITER_SELECT_SUBSCRIBED |
                                    MAILBOX_LIST_ITER_RETURN_NO_FLAGS |
                                    MAILBOX_LIST_ITER_NO_AUTO_BOXES);
  while ((info = mailbox_list_iter_next(iter)) != NULL) {
    name = t_strdup(mailbox_list_get_storage_name(list, info->vname));
    array_push_back(&local, &name);
  }
  (void)mailbox_list_iter_deinit(&iter);

  /* here and not there: unsubscribed on another host */
  array_foreach_elem(&local, name) {

    const char *wanted;
    bool known = FALSE;

    array_foreach_elem(&remote, wanted)
      if (strcmp(wanted, name) == 0)
        known = TRUE;

    if (!known) {
      (void)slist->module_ctx.super.set_subscribed(list, name, FALSE);
      changed = TRUE;
    }
  }

  /* there and not here: subscribed on another host */
  const char *wanted;

  array_foreach_elem(&remote, wanted) {

    bool have = FALSE;

    array_foreach_elem(&local, name)
      if (strcmp(name, wanted) == 0)
        have = TRUE;

    if (!have) {
      (void)slist->module_ctx.super.set_subscribed(list, wanted, TRUE);
      changed = TRUE;
    }
  }

  /* the listing read the file before it came here: once more */
  if (changed)
    (void)mailbox_list_iter_subscriptions_refresh(list);
}

/** Subscribing goes to the database first, then to the local file. */
static int s3box_list_set_subscribed(struct mailbox_list *list,
                                     const char *name, bool set) {

  struct s3box_list *slist = S3BOX_LIST_CONTEXT(list);
  s3boxDbError_t error;

  if (s3boxDbSubscribe(list->ns->user->username,
                       subscription_key(list, name), set, &error) < 0) {
    mailbox_list_set_critical(list, "s3box: %s %s: %s",
                              set ? "subscribing" : "unsubscribing", name,
                              error.why);
    return -1;
  }

  return slist->module_ctx.super.set_subscribed(list, name, set);
}

/**
 * The local mailboxes made as the database has them (s3box_reconcile), once:
 * the reconcile's own listing goes straight through. 0 when one was running
 * already.
 */
int s3box_reconcile_list(struct mailbox_list *list, bool subscriptions) {

  /* none on an alias namespace's list (s3box_list_created) */
  struct s3box_list *slist = MODULE_CONTEXT(list, s3box_list_module);
  int ret;

  if (slist == NULL || slist->reconciling)
    return 0;

  slist->reconciling = TRUE;
  T_BEGIN {
    ret = s3box_reconcile(list->ns);
    if (subscriptions)
      reconcile_subscriptions(list, slist);
  } T_END;
  slist->reconciling = FALSE;
  return ret;
}

/**
 * Every listing starts with the database: a mailbox another host created a
 * moment ago is in this LIST, one it deleted is not. One query and a stat
 * per mailbox.
 */
static struct mailbox_list_iterate_context *
s3box_list_iter_init(struct mailbox_list *list, const char *const *patterns,
                     enum mailbox_list_iter_flags flags) {

  struct s3box_list *slist = S3BOX_LIST_CONTEXT(list);

  (void)s3box_reconcile_list(list, TRUE);
  return slist->module_ctx.super.iter_init(list, patterns, flags);
}

static void s3box_list_created(struct mailbox_list *list) {

  struct mailbox_list_vfuncs *v = list->vlast;
  struct s3box_list *slist;

  if (strcmp(list->mail_set->mail_driver, S3BOX_STORAGE_NAME) != 0 ||
      list->ns->alias_for != NULL)
    return;

  slist = p_new(list->pool, struct s3box_list, 1);
  slist->module_ctx.super = *v;
  list->vlast = &slist->module_ctx.super;
  v->iter_init = s3box_list_iter_init;
  v->set_subscribed = s3box_list_set_subscribed;
  MODULE_CONTEXT_SET(list, s3box_list_module, slist);
}

/* ------------------------------------------------------------- metrics */

/**
 * Every database transaction an event, s3box_db_finished: what (field
 * `what`), how long (the event's duration), `attempts` and, when it failed,
 * `error_code`. For Dovecot's metrics:
 *
 *   metric s3box_db {
 *     filter = event=s3box_db_finished
 *     group_by = what
 *   }
 */
static struct event_category event_category_s3box_db = {.name = "s3box-db"};
static struct event *s3box_event;

static void *observe_begin(const char *what) {

  struct event *event = event_create(s3box_event);

  event_add_str(event, "what", what);
  return event;
}

static void observe_end(void *token, int attempts, int ok, const char *state) {

  struct event *event = token;

  event_add_int(event, "attempts", attempts);
  if (!ok)
    event_add_str(event, "error_code", state[0] != '\0' ? state : "-");

  struct timeval created, now;
  long long usecs;

  event_get_create_time(event, &created);
  i_gettimeofday(&now);
  usecs = timeval_diff_usecs(&now, &created);
  e_debug(event_create_passthrough(event)
              ->set_name("s3box_db_finished")
              ->event(),
          "%s: %s after %d attempt(s), %lld.%03lld ms",
          event_find_field_recursive_str(event, "what"),
          ok ? "done" : "failed", attempts, usecs / 1000, usecs % 1000);
  event_unref(&event);
}

static struct mail_storage_hooks s3box_hooks = {
    .mailbox_list_created = s3box_list_created,
};

void s3box_plugin_init(struct module *module) {

  s3box_event = event_create(NULL);
  event_add_category(s3box_event, &event_category_s3box_db);
  event_set_append_log_prefix(s3box_event, "s3box: ");
  s3boxDbObserve(observe_begin, observe_end);

  fs_class_register(&fs_class_s3);
  dict_driver_register(&dict_driver_s3box);
  s3box_acl_register();
  mail_storage_class_register(&s3box_storage);
  mail_storage_hooks_add(module, &s3box_hooks);
}

void s3box_plugin_deinit(void) {

  mail_storage_hooks_remove(&s3box_hooks);
  mail_storage_class_unregister(&s3box_storage);
  dict_driver_unregister(&dict_driver_s3box);
  s3box_acl_unregister();
  s3boxDbClose();
  s3boxDbObserve(NULL, NULL);
  s3box_notify_deinit();
  event_unref(&s3box_event);
}
