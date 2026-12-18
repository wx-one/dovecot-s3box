/**
 * acl_driver = s3box: ACLs in the s3box database instead of a dovecot-acl
 * file beside the index, which would be one host's alone.
 *
 * A mailbox's ACL is one row holding the lines a dovecot-acl file would,
 * with a version every write moves on. Reading parses the lines; writing
 * reads, changes and writes back only if the version is still the one read,
 * and does it again if another host came first. Global ACLs from the
 * configuration (acl { ... }) apply on top, as with vfile.
 *
 * The ACL plugin is a module of its own, loaded before this one when it is
 * loaded at all. Its functions are referenced weakly, so s3box loads without
 * it, and registers the driver only when it is there.
 */
#include "lib.h"
#include "array.h"
#include "bsearch-insert-pos.h"
#include "ioloop.h"
#include "str.h"
#include "strescape.h"
#include "mail-namespace.h"
#include "mailbox-list-private.h"
#include "acl-api-private.h"
#include "acl-cache.h"
#include "acl-plugin.h"
#include "acl-lookup-dict.h"

#include "s3box-db.h"
#include "s3box-storage.h"

/* weak: resolved from the ACL plugin when it is loaded, NULL otherwise */
extern __typeof__(acl_lookup_dict_rebuild) acl_lookup_dict_rebuild __attribute__((weak));
extern __typeof__(acl_user_module) acl_user_module __attribute__((weak));
extern __typeof__(acl_backend_register) acl_backend_register __attribute__((weak));
extern __typeof__(acl_backend_unregister) acl_backend_unregister __attribute__((weak));
extern __typeof__(acl_cache_init) acl_cache_init __attribute__((weak));
extern __typeof__(acl_cache_deinit) acl_cache_deinit __attribute__((weak));
extern __typeof__(acl_cache_flush) acl_cache_flush __attribute__((weak));
extern __typeof__(acl_cache_get_validity) acl_cache_get_validity __attribute__((weak));
extern __typeof__(acl_cache_set_validity) acl_cache_set_validity __attribute__((weak));
extern __typeof__(acl_rights_parse_line) acl_rights_parse_line __attribute__((weak));
extern __typeof__(acl_rights_sort) acl_rights_sort __attribute__((weak));
extern __typeof__(acl_rights_cmp) acl_rights_cmp __attribute__((weak));
extern __typeof__(acl_rights_write_id) acl_rights_write_id __attribute__((weak));
extern __typeof__(acl_rights_has_nonowner_lookup_changes) acl_rights_has_nonowner_lookup_changes __attribute__((weak));
extern __typeof__(acl_right_names_modify) acl_right_names_modify __attribute__((weak));
extern __typeof__(acl_right_names_write) acl_right_names_write __attribute__((weak));
extern __typeof__(acl_id_is_valid) acl_id_is_valid __attribute__((weak));
extern __typeof__(acl_object_rebuild_cache) acl_object_rebuild_cache __attribute__((weak));
extern __typeof__(acl_backend_get_mailbox_acl) acl_backend_get_mailbox_acl __attribute__((weak));
extern __typeof__(acl_backend_get_default_object) acl_backend_get_default_object __attribute__((weak));
extern __typeof__(acl_default_object_list_init) acl_default_object_list_init __attribute__((weak));
extern __typeof__(acl_default_object_list_next) acl_default_object_list_next __attribute__((weak));
extern __typeof__(acl_default_object_list_deinit) acl_default_object_list_deinit __attribute__((weak));

/* how often a write that lost the race is done again */
#define ACL_RETRIES 10

struct s3box_acl_validity {
  uint64_t version;
  time_t read_at;
};

struct s3box_acl_lookups {
  struct acl_mailbox_list_context ctx;
  pool_t pool;
  ARRAY_TYPE(const_string) names;
  unsigned int next;
};

/** Whose ACLs these are: the mailboxes' owner, also in a shared namespace. */
static const char *owner_of(struct acl_backend *backend) {
  return s3box_owner(mailbox_list_get_namespace(backend->list));
}

static struct acl_backend *s3box_acl_alloc(void) {

  pool_t pool = pool_alloconly_create("s3box ACL backend", 512);
  struct acl_backend *backend = p_new(pool, struct acl_backend, 1);

  backend->pool = pool;
  return backend;
}

static int s3box_acl_init(struct acl_backend *backend,
                          const char **error_r ATTR_UNUSED) {

  backend->cache = acl_cache_init(backend, sizeof(struct s3box_acl_validity));
  return 0;
}

static void s3box_acl_deinit(struct acl_backend *backend) {
  pool_unref(&backend->pool);
}

/* ---------------------------------------------------------------- objects */

static struct acl_object *s3box_acl_object_init(struct acl_backend *backend,
                                                const char *name) {

  struct acl_object *aclobj = i_new(struct acl_object, 1);

  aclobj->backend = backend;
  aclobj->name = i_strdup(name);
  return aclobj;
}

static bool has_acl(struct acl_backend *backend, const char *name) {

  s3boxDbError_t error;
  PGresult *rows = s3boxDbAcls(owner_of(backend), name, &error);
  bool found;

  if (rows == NULL)
    return FALSE;

  found = PQntuples(rows) > 0 && PQgetvalue(rows, 0, 1)[0] != '\0';
  PQclear(rows);
  return found;
}

/** A new mailbox takes the ACL of the nearest parent that has one. */
static struct acl_object *
s3box_acl_object_init_parent(struct acl_backend *backend,
                             const char *child_name) {

  char sep = mailbox_list_get_hierarchy_sep(backend->list);
  const char *name = child_name;
  const char *at;

  while ((at = strrchr(name, sep)) != NULL) {
    name = t_strdup_until(name, at);
    if (has_acl(backend, name))
      return s3box_acl_object_init(backend, name);
  }

  return s3box_acl_object_init(backend,
                               acl_backend_get_default_object(backend)->name);
}

static void s3box_acl_object_deinit(struct acl_object *aclobj) {

  if (array_is_created(&aclobj->rights))
    array_free(&aclobj->rights);
  if (aclobj->rights_pool != NULL)
    pool_unref(&aclobj->rights_pool);
  i_free(aclobj->name);
  i_free(aclobj);
}

/** The ACL read again, if it changed or the cache is past its time. */
static int s3box_acl_refresh(struct acl_object *aclobj, bool force) {

  struct acl_backend *backend = aclobj->backend;
  struct s3box_acl_validity *old, validity;
  struct acl_rights rights;
  s3boxDbError_t error;
  const char *const *lines, *problem;
  PGresult *rows;

  old = acl_cache_get_validity(backend->cache, aclobj->name);

  if (!force && old != NULL &&
      ioloop_time - old->read_at < (time_t)backend->set->acl_cache_ttl)
    return 0;

  rows = s3boxDbAcls(owner_of(backend), aclobj->name, &error);

  if (rows == NULL) {
    e_error(backend->event, "s3box acl: reading %s: %s", aclobj->name,
            error.why);
    return -1;
  }

  i_zero(&validity);
  validity.read_at = ioloop_time;
  validity.version = PQntuples(rows) > 0
                         ? strtoull(PQgetvalue(rows, 0, 2), NULL, 10)
                         : 0;

  /* the same as before: only the time it was looked at is new */
  if (old != NULL && old->version == validity.version &&
      array_is_created(&aclobj->rights)) {
    old->read_at = validity.read_at;
    PQclear(rows);
    return 0;
  }

  if (!array_is_created(&aclobj->rights)) {
    aclobj->rights_pool = pool_alloconly_create("s3box acl rights", 256);
    i_array_init(&aclobj->rights, 16);
  } else {
    array_clear(&aclobj->rights);
    p_clear(aclobj->rights_pool);
  }

  if (acl_backend_get_mailbox_acl(backend, aclobj) < 0) {
    PQclear(rows);
    return -1;
  }

  lines = PQntuples(rows) > 0 ? t_strsplit(PQgetvalue(rows, 0, 1), "\n")
                              : t_strsplit("", "\n");

  for (; *lines != NULL; lines++) {

    if (**lines == '\0' || **lines == '#')
      continue;

    if (acl_rights_parse_line(*lines, aclobj->rights_pool, &rights,
                              &problem) < 0) {
      e_error(backend->event, "s3box acl: %s: %s", aclobj->name, problem);
      continue;
    }

    array_push_back(&aclobj->rights, &rights);
  }

  PQclear(rows);

  acl_rights_sort(aclobj);
  acl_object_rebuild_cache(aclobj);
  acl_cache_set_validity(backend->cache, aclobj->name, &validity);
  return 0;
}

static int s3box_acl_object_refresh_cache(struct acl_object *aclobj) {
  return s3box_acl_refresh(aclobj, FALSE);
}

/** The sharing map (acl_sharing_map) made to match, as vfile does. */
static int rebuild_sharing(struct acl_backend *backend) {

  struct mail_namespace *ns = mailbox_list_get_namespace(backend->list);
  struct acl_user *auser = ACL_USER_CONTEXT(ns->user);

  if (auser == NULL || auser->acl_lookup_dict == NULL)
    return 0;
  return acl_lookup_dict_rebuild(auser->acl_lookup_dict,
                                 backend->set->acl_dict_index);
}

/* ---------------------------------------------------------------- writing */

static bool modify_right(struct acl_object *aclobj, unsigned int idx,
                         const struct acl_rights_update *update) {

  struct acl_rights *right = array_idx_modifiable(&aclobj->rights, idx);
  bool c1, c2;

  c1 = acl_right_names_modify(aclobj->rights_pool, &right->rights,
                              update->rights.rights, update->modify_mode);
  c2 = acl_right_names_modify(aclobj->rights_pool, &right->neg_rights,
                              update->rights.neg_rights,
                              update->neg_modify_mode);

  if ((right->rights == NULL || right->rights[0] == NULL) &&
      (right->neg_rights == NULL || right->neg_rights[0] == NULL)) {
    /* nothing left for this identifier */
    array_delete(&aclobj->rights, idx, 1);
    c1 = TRUE;
  }

  return c1 || c2;
}

static bool add_right(struct acl_object *aclobj, unsigned int idx,
                      const struct acl_rights_update *update) {

  struct acl_rights right;
  bool c1, c2;

  if (update->modify_mode == ACL_MODIFY_MODE_REMOVE &&
      update->neg_modify_mode == ACL_MODIFY_MODE_REMOVE)
    return FALSE;

  i_zero(&right);
  right.id_type = update->rights.id_type;
  right.identifier = p_strdup(aclobj->rights_pool, update->rights.identifier);

  c1 = acl_right_names_modify(aclobj->rights_pool, &right.rights,
                              update->rights.rights, update->modify_mode);
  c2 = acl_right_names_modify(aclobj->rights_pool, &right.neg_rights,
                              update->rights.neg_rights,
                              update->neg_modify_mode);

  if (c1 || c2) {
    array_insert(&aclobj->rights, idx, &right, 1);
    return TRUE;
  }

  return FALSE;
}

/** One line as a dovecot-acl file has it. */
static void write_right(string_t *dest, const struct acl_rights *right,
                        bool neg) {

  string_t *id = t_str_new(64);

  if (neg)
    str_append_c(id, '-');
  acl_rights_write_id(id, right);

  if (strchr(str_c(id), ' ') != NULL)
    str_printfa(dest, "\"%s\"", str_escape(str_c(id)));
  else
    str_append_str(dest, id);

  str_append_c(dest, ' ');
  acl_right_names_write(dest, neg ? right->neg_rights : right->rights);
  str_append_c(dest, '\n');
}

static const char *serialize(struct acl_object *aclobj) {

  const struct acl_rights *rights;
  unsigned int count;
  string_t *content = t_str_new(256);

  /* sorted with the global ones last, and those are not this ACL's */
  rights = array_get(&aclobj->rights, &count);
  for (unsigned int i = 0; i < count && !rights[i].global; i++) {
    if (rights[i].rights != NULL)
      write_right(content, &rights[i], FALSE);
    if (rights[i].neg_rights != NULL)
      write_right(content, &rights[i], TRUE);
  }

  return str_c(content);
}

static int s3box_acl_object_update(struct acl_object *aclobj,
                                   const struct acl_rights_update *update) {

  struct acl_backend *backend = aclobj->backend;
  s3boxDbError_t error;

  i_assert(!update->rights.global);

  /* no T_BEGIN: every way out of the loop is a return */
  for (int attempt = 0; attempt < ACL_RETRIES; ++attempt) {

    struct s3box_acl_validity *validity;
    unsigned int idx;
    bool changed;
    int ret;

    /* from the database, not the cache: what is changed is what is there */
    if (s3box_acl_refresh(aclobj, TRUE) < 0)
      return -1;

    if (!array_bsearch_insert_pos(&aclobj->rights, &update->rights,
                                  acl_rights_cmp, &idx))
      changed = add_right(aclobj, idx, update);
    else
      changed = modify_right(aclobj, idx, update);

    if (!changed)
      return 0;

    validity = acl_cache_get_validity(backend->cache, aclobj->name);
    ret = s3boxDbAclPut(owner_of(backend), aclobj->name, serialize(aclobj),
                        validity != NULL ? validity->version : 0, &error);

    /* either way the cache is no longer what the database has */
    acl_cache_flush(backend->cache, aclobj->name);

    if (ret < 0) {
      e_error(backend->event, "s3box acl: writing %s: %s", aclobj->name,
              error.why);
      return -1;
    }

    if (ret > 0) {
      /* whether someone else can now see it, or no longer */
      if (acl_rights_has_nonowner_lookup_changes(&update->rights) ||
          update->modify_mode == ACL_MODIFY_MODE_REPLACE ||
          update->modify_mode == ACL_MODIFY_MODE_CLEAR)
        (void)rebuild_sharing(backend);
      return 0;
    }
  }

  e_error(backend->event, "s3box acl: %s kept changing under the update",
          aclobj->name);
  return -1;
}

static int s3box_acl_last_changed(struct acl_object *aclobj ATTR_UNUSED,
                                  time_t *last_changed_r) {
  *last_changed_r = 0;
  return 0;
}

/* ------------------------------------------------------- shared lookups */

/** This owner's mailboxes someone else may look up: what a share offers. */
static struct acl_mailbox_list_context *
s3box_acl_lookups_init(struct acl_backend *backend) {

  pool_t pool = pool_alloconly_create("s3box acl lookups", 512);
  struct s3box_acl_lookups *ctx = p_new(pool, struct s3box_acl_lookups, 1);
  s3boxDbError_t error;
  PGresult *rows;

  ctx->ctx.backend = backend;
  ctx->pool = pool;
  p_array_init(&ctx->names, pool, 8);

  rows = s3boxDbAcls(owner_of(backend), NULL, &error);

  if (rows == NULL) {
    ctx->ctx.failed = TRUE;
    ctx->ctx.error = p_strdup(pool, error.why);
    return &ctx->ctx;
  }

  for (int row = 0; row < PQntuples(rows); ++row) T_BEGIN {

    const char *const *lines = t_strsplit(PQgetvalue(rows, row, 1), "\n");
    struct acl_rights rights;
    const char *problem;
    bool shared = FALSE;

    for (; *lines != NULL && !shared; lines++)
      if (**lines != '\0' &&
          acl_rights_parse_line(*lines, pool_datastack_create(), &rights,
                                &problem) == 0)
        shared = acl_rights_has_nonowner_lookup_changes(&rights);

    if (shared) {
      const char *name = p_strdup(pool, PQgetvalue(rows, row, 0));
      array_push_back(&ctx->names, &name);
    }
  } T_END;

  PQclear(rows);
  return &ctx->ctx;
}

static bool s3box_acl_lookups_next(struct acl_mailbox_list_context *_ctx,
                                   const char **name_r) {

  struct s3box_acl_lookups *ctx =
      container_of(_ctx, struct s3box_acl_lookups, ctx);

  if (ctx->next >= array_count(&ctx->names))
    return FALSE;

  *name_r = array_idx_elem(&ctx->names, ctx->next++);
  return TRUE;
}

static int s3box_acl_lookups_deinit(struct acl_mailbox_list_context *_ctx) {

  struct s3box_acl_lookups *ctx =
      container_of(_ctx, struct s3box_acl_lookups, ctx);
  int ret = ctx->ctx.failed ? -1 : 0;

  if (ctx->ctx.failed)
    e_error(ctx->ctx.backend->event, "s3box acl: listing shares: %s",
            ctx->ctx.error);

  pool_unref(&ctx->pool);
  return ret;
}

/* the list is asked of the database each time: only the map to redo */
static int s3box_acl_lookups_rebuild(struct acl_backend *backend) {
  return rebuild_sharing(backend);
}

static const struct acl_backend_vfuncs s3box_acl_backend = {
    .name = "s3box",
    .alloc = s3box_acl_alloc,
    .init = s3box_acl_init,
    .deinit = s3box_acl_deinit,
    .nonowner_lookups_iter_init = s3box_acl_lookups_init,
    .nonowner_lookups_iter_next = s3box_acl_lookups_next,
    .nonowner_lookups_iter_deinit = s3box_acl_lookups_deinit,
    .nonowner_lookups_rebuild = s3box_acl_lookups_rebuild,
    .object_init = s3box_acl_object_init,
    .object_init_parent = s3box_acl_object_init_parent,
    .object_deinit = s3box_acl_object_deinit,
    .object_refresh_cache = s3box_acl_object_refresh_cache,
    .object_update = s3box_acl_object_update,
    .last_changed = s3box_acl_last_changed,
    .object_list_init = acl_default_object_list_init,
    .object_list_next = acl_default_object_list_next,
    .object_list_deinit = acl_default_object_list_deinit,
};

void s3box_acl_register(void) {
  if (acl_backend_register != NULL)
    acl_backend_register(&s3box_acl_backend);
}

void s3box_acl_unregister(void) {
  if (acl_backend_unregister != NULL)
    acl_backend_unregister(s3box_acl_backend.name);
}
