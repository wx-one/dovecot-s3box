/**
 * The module the config process loads from `settings/`.
 *
 * It declares the driver's settings and nothing else, so doveconf, doveadm
 * and every service accept `fs_s3_*` without loading the driver - and with
 * it libcurl and the task runtime - into a process that never talks to S3.
 */
#include "lib.h"
#include "settings-parser.h"
#include "module-dir.h"

#include "fs-s3-settings.h"

const char *fs_s3_version = DOVECOT_ABI_VERSION;

const struct setting_parser_info *fs_s3_set_infos[] = {
    &fs_s3_setting_parser_info,
    NULL,
};

void fs_s3_init(struct module *module);
void fs_s3_deinit(void);

void fs_s3_init(struct module *module ATTR_UNUSED) {}
void fs_s3_deinit(void) {}
