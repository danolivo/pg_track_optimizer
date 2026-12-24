# pg_track_optimizer — instructions for Claude

PostgreSQL extension (C, PGXS) that compares planner estimates with actual
execution and keeps per-query statistics in shared memory (DSM registry,
DSA + dshash), with an optional on-disk snapshot in `pg_stat_tmp/`.
Supported PostgreSQL: 17, 18 and master (19devel). CI: `.github/workflows/`.

## Working rules

- Commit as the maintainer: `Andrei Lepikhov <lepihov@gmail.com>`, never as
  Claude. Push to a branch and open a PR; do not push to `main`.
- Never put customer names, PII or other private data into code, tests,
  commit messages, issues or PRs.
- No upgrade scripts between versions for now. While a version is not yet
  tagged (`git ls-remote --tags origin`), change its
  `pg_track_optimizer--<version>.sql` in place.
- GitHub from a cloud session: GraphQL is blocked, use REST
  (`gh api repos/danolivo/pg_track_optimizer/...`), including for opening PRs.

## Reviews

- CodeRabbit: request only the free incremental review with an issue comment
  `@coderabbitai review` — never `full review`. The free allowance is one
  review per hour, shared with other sessions; if CodeRabbit answers
  "Review limit reached", wait the stated time and retry.
- Run the review/fix loop until a review comes back without actionable
  comments. Verify every finding against the code before changing anything;
  reply in the thread with reasoning when a finding is wrong.
- If the CodeRabbit review gets taken by another session, review with one of
  the skills `pg-code-review`, `andres-freund-reviewer`, `michael`,
  `torvalds-reviewer` instead, and post the result on the PR.
- Draft PRs are not reviewed automatically: open side PRs as drafts while a
  review loop on another PR needs the hourly allowance.

## Build and test

Build PostgreSQL from source with
`--enable-cassert --enable-tap-tests --enable-injection-points`, and install
`src/test/modules/injection_points` (TAP tests 004 and 009 need it; they skip
without it). `initdb` refuses to run as root: run tests as an unprivileged
user.

```sh
export PATH=<pg-install>/bin:$PATH
make USE_PGXS=1 && make USE_PGXS=1 install
# regression tests: against a running server with
#   shared_preload_libraries = 'pg_track_optimizer'
#   pg_track_optimizer.mode = 'forced'
#   search_path = 'pgto, "$user", public'
make USE_PGXS=1 installcheck        # also runs t/*.pl when TAP_TESTS is set
```

Run both the regression suite (`sql/`, `expected/`) and the TAP tests (`t/`)
on every supported major version before pushing. A new behaviour gets a
test; a failure path that is hard to reach gets an injection point
(`PGTO_INJECTION_POINT(...)`) and a TAP test.

## Code conventions

- PostgreSQL backend style: tabs, BSD braces, comments explain *why*.
  User-facing errors use `ereport()` with an SQLSTATE and the
  `[pg_track_optimizer] ...` prefix; "cannot happen" uses `elog()`.
- The statistics file is an optional cache: no defect in it may abort the
  user query that triggers the load — report at WARNING and continue empty.
- Shared entries use a publish-last validity marker (`query_ptr`, a
  directory entry's `state`): mark invalid first, assign the real pointer as
  the very last store. Keep that pattern for anything new in shared memory.
- Never destroy a published hash table at runtime; delete entries one by one.
- Any change to the on-disk format or to a shared-memory structure bumps the
  data layout version constant (`DATA_FORMAT_VERSION`); the version is part
  of the DSM segment and file names, and the root checks structure sizes on
  attach.
- The memory budget (`pg_track_optimizer.hash_mem`) is one for all databases
  and all library versions running at once; charge and release in pairs
  (`entry_charge()` / `entry_release()`).
- README.md is the user documentation: update it with any user-visible change.
