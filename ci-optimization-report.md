# Gateway CI runner minutes

Base branch `development` at `db8f091d3f2d7e3cd6b2b9c248837abb73bd5ee5`, tree `a8a6fbd44a1108eb31ad724afc455904fe8c3db9`. The checkout contains two workflow files and no local composite actions. The public Actions catalog can include workflows from other revisions and workflows managed by GitHub.

## Checklist

- [x] Read project guidance, CI documentation and the two tracked workflow definitions. Assign workflow inventory, implementation and independent validation.
- [ ] Reconcile the public catalog and record job costs.
- [x] Serialize overlapping package requests for the same ref and commit. Both tag and manual triggers still build and verify both archives.
- [ ] Scope the PR and push checks.
- [ ] Verify workflow syntax, check names, changed-path decisions and native registration. Record commands, estimates and owner actions.

## Dependency reuse

- [x] Cache the two expensive SQLite compilation outputs. Every suite runner still downloads and verifies the pinned SHA-256, configures SQLite 3.54.0, runs Make, links the shared library, installs it, and runs the driver's in-namespace version probe. Exact cache keys cover the ARM runner image/version, installed packages, source archive, Makefile, generated configuration header and CI workflow. The existing C++ compiler caches and fresh release builds remain independent.
- Local x86_64 reproduction used two clean extractions of the verified tarball at the same build path. For each, run `./configure --prefix=/usr/local --disable-static --disable-readline CFLAGS='-O2 -DSQLITE_DQS=3'`, `make -j4` and `make install DESTDIR="$stage"`. Restore only `sqlite3.o` and `sqlite3` before the second Make. The keys matched, Make took 38.40 s cold and 0.03 s restored, and `diff -rq "$cold/usr" "$restored/usr"` found identical installed trees. Both installations returned `3.54.0|double-quoted-string` for the version and DQS probe.
