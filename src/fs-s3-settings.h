#ifndef FS_S3_SETTINGS_H
#define FS_S3_SETTINGS_H

struct fs_s3_settings {
  pool_t pool;

  /** http(s)://host[:port][/path] - the endpoint, without the bucket */
  const char *fs_s3_url;
  const char *fs_s3_bucket;
  const char *fs_s3_region;
  const char *fs_s3_access_key;
  const char *fs_s3_secret_key;

  /** put in front of every path, so several fs can share a bucket */
  const char *fs_s3_prefix;

  /** bucket.host/key rather than host/bucket/key */
  bool fs_s3_virtual_host;

  unsigned int fs_s3_connect_timeout;
  unsigned int fs_s3_stall_timeout;
};

extern const struct setting_parser_info fs_s3_setting_parser_info;

#endif
