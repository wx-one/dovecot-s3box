/**
 * s3box-migrate: the schema of the mail state, with its migrations compiled
 * in. db-migrate's own commands - up, down, reset, check - against the
 * database database.json names (or DATABASE_URL).
 */
#include <db_migrate.h>

int main(int argc, char **argv) { return dbmCli(argc, argv); }
