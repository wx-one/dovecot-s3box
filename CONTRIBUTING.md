# Contributing to dovecot-s3box

Thank you for considering a contribution. dovecot-s3box keeps Dovecot's mail in S3 and its state in
CockroachDB, so that any number of hosts serve the same mailbox; contributions that keep it correct
across hosts, and fast, are very welcome.

## Questions and ideas

- Questions and ideas: [GitHub Discussions](https://github.com/wx-one/dovecot-s3box/discussions)
- Bugs and concrete feature requests: [issues](https://github.com/wx-one/dovecot-s3box/issues)
- Security issues: see [SECURITY.md](SECURITY.md), never a public issue

A behaviour that differs from Dovecot's own storages without a documented reason (see "Limits" in the
README) is a bug. Please include the configuration (`doveconf -n`, without secrets) and the commands that
show it.

## Development

How to build and test is described in the README under [Building](README.md#building) and
[Testing](README.md#testing). In short, with the metalang compiler at `/opt/meta` (copied out of the
image named in `ci/meta-image`) and meta-db-migrate from `ci/dbm.sh`:

```sh
make dovecot
make DBM=/opt/dbm/opt/meta-db-migrate DBM_META_ROOT=/opt/dbm/opt/meta
ci/services.sh            # a CockroachDB and a MinIO in Docker, with the schema
make test
```

Before you open a pull request:

- `make` builds without warnings, and `test/run.sh` and `test/s3box.sh` pass. A change that concerns
  more than one host comes with a test in `test/s3box.sh` that runs it on both.
- I/O goes through the meta runtime (`meta_fetch`, `meta_pg`, tasks); nothing blocks a Dovecot process's
  event loop.
- A schema change is a new migration in `db/migrations/`, schema (DDL) and data (DML) in separate
  migrations. A migration that has been released is never changed.
- The README says what changed where behaviour or configuration changed.

## Commits and pull requests

- One topic per pull request. Small pull requests are reviewed faster.
- Commit messages say what changed and why, in plain English. Prefix them with `fix:`, `feat:`, `docs:`,
  `test:`, `chore:` or `perf:`.
- Contributions are licensed under the [EUPL-1.2](LICENSE), the project's licence. By opening a pull request
  you confirm that you have the right to contribute the code under that licence.

## Code of conduct

Everyone taking part in the project is expected to follow the [code of conduct](CODE_OF_CONDUCT.md).
