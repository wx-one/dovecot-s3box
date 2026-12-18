/**
 * The settings of the s3box storage. Compiled into the storage plugin, which
 * reads them, and into the config module in settings/, so doveconf knows
 * them without loading the plugin.
 *
 *   mail_driver = s3box
 *   s3box_db = host=crdb.example port=26257 dbname=mail user=dovecot
 *   s3box_notify_dir = /run/s3box-notify   # with s3box-notify running
 *   s3box {
 *     fs s3 { ... }        # where the messages are
 *   }
 */
#include "lib.h"
#include "settings-parser.h"

#include "s3box-settings.h"

#undef DEF
#define DEF(type, name) \
  SETTING_DEFINE_STRUCT_##type(#name, name, struct s3box_settings)

static const struct setting_define s3box_setting_defines[] = {
    {.type = SET_FILTER_NAME, .key = "s3box"},
    DEF(STR, s3box_db),
    DEF(STR, s3box_notify_dir),
    DEF(UINT, s3box_index_snapshot),

    SETTING_DEFINE_LIST_END};

static const struct s3box_settings s3box_default_settings = {
    .s3box_db = "",
    .s3box_notify_dir = "",
    .s3box_index_snapshot = 50000,
};

static const struct setting_keyvalue s3box_default_settings_keyvalue[] = {
    {"s3box/mail_path", "%{home}/s3box"},
    {NULL, NULL},
};

const struct setting_parser_info s3box_setting_parser_info = {
    .name = "s3box",

    .defines = s3box_setting_defines,
    .defaults = &s3box_default_settings,
    .default_settings = s3box_default_settings_keyvalue,

    .struct_size = sizeof(struct s3box_settings),
    .pool_offset1 = 1 + offsetof(struct s3box_settings, pool),
};
