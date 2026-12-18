/**
 * The config module for s3box, loaded from settings/ by doveconf and every
 * service: it declares s3box_db and the `s3box { }` filter and nothing else,
 * so no process loads libpq to read a config.
 */
#include "lib.h"
#include "settings-parser.h"
#include "module-dir.h"

#include "s3box-settings.h"

const char *s3box_version = DOVECOT_ABI_VERSION;

const struct setting_parser_info *s3box_set_infos[] = {
    &s3box_setting_parser_info,
    NULL,
};

void s3box_init(struct module *module);
void s3box_deinit(void);

void s3box_init(struct module *module ATTR_UNUSED) {}
void s3box_deinit(void) {}
