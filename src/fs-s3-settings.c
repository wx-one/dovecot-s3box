/**
 * The settings of the s3 fs driver, as Dovecot 2.4 declares settings.
 *
 * Compiled into both modules: the driver reads them with `settings_get`, and
 * the small module in `settings/` hands them to the config process, which
 * refuses any setting nobody declared. A driver that only read them would be
 * configured with names doveconf calls unknown.
 *
 *   fs s3 {
 *     fs_driver = s3
 *     fs_s3_url = http://127.0.0.1:9000
 *     fs_s3_bucket = mail
 *     fs_s3_access_key = ...
 *     fs_s3_secret_key = ...
 *   }
 */
#include "lib.h"
#include "settings-parser.h"

#include "fs-s3-settings.h"

#undef DEF
#define DEF(type, name) \
  SETTING_DEFINE_STRUCT_##type(#name, name, struct fs_s3_settings)

static const struct setting_define fs_s3_setting_defines[] = {
    DEF(STR, fs_s3_url),
    DEF(STR, fs_s3_bucket),
    DEF(STR, fs_s3_region),
    DEF(STR, fs_s3_access_key),
    DEF(STR, fs_s3_secret_key),
    DEF(STR, fs_s3_prefix),
    DEF(BOOL, fs_s3_virtual_host),
    DEF(TIME, fs_s3_connect_timeout),
    DEF(TIME, fs_s3_stall_timeout),

    SETTING_DEFINE_LIST_END};

static const struct fs_s3_settings fs_s3_default_settings = {
    .fs_s3_url = "",
    .fs_s3_bucket = "",
    .fs_s3_region = "us-east-1",
    .fs_s3_access_key = "",
    .fs_s3_secret_key = "",
    .fs_s3_prefix = "",
    .fs_s3_virtual_host = FALSE,
    .fs_s3_connect_timeout = 10,
    .fs_s3_stall_timeout = 60,
};

const struct setting_parser_info fs_s3_setting_parser_info = {
    .name = "fs_s3",

    .defines = fs_s3_setting_defines,
    .defaults = &fs_s3_default_settings,

    .struct_size = sizeof(struct fs_s3_settings),
    .pool_offset1 = 1 + offsetof(struct fs_s3_settings, pool),
};
