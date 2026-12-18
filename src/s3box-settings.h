#ifndef S3BOX_SETTINGS_H
#define S3BOX_SETTINGS_H

struct s3box_settings {
  pool_t pool;

  /** libpq's connection string for the mail state: `host=... dbname=...` */
  const char *s3box_db;

  /**
   * Where s3box-notify touches a file per mailbox that changed: IDLE then
   * hears of another host's changes at once. Empty: IDLE asks the database
   * every few seconds instead.
   */
  const char *s3box_notify_dir;

  /**
   * A mailbox of at least this many messages, rebuilt from the database,
   * leaves its index in S3 (i/<mailbox id>) for the next host to start
   * from. 0: never.
   */
  unsigned int s3box_index_snapshot;
};

extern const struct setting_parser_info s3box_setting_parser_info;

#endif
