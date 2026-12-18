### What this changes

Describe the change and why it is needed. If it addresses an issue, link it
here (for example `Fixes #123`), not in the title.

### How it was tested

Describe how you verified the change: which of the suites in `test/` ran,
against which Dovecot, CockroachDB and S3.

### Checklist

- [ ] I have read [CONTRIBUTING.md](https://github.com/wx-one/dovecot-s3box/blob/main/CONTRIBUTING.md)
- [ ] `make` builds without warnings; `test/run.sh` and `test/s3box.sh` pass
- [ ] Tests cover the change
- [ ] A schema change is a new migration; no migration that ran was changed
- [ ] The README is updated where behaviour or configuration changed
- [ ] The branch is rebased onto `main`
