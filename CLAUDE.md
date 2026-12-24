# pg_track_optimizer — project principles

PostgreSQL extension that compares planner estimates with actual execution
and keeps per-query statistics in shared memory.

## Current status: not used in production

For now we assume the extension is not used in production installations.
Therefore:

1. **No upgrades.** A new version takes no care of the artefacts of the
   previous one. Any update means dropping the extension and cleaning up
   everything that may have been left behind.
2. **Do not overcomplicate, tests above all.** If something is hard to
   reproduce and reproducing it would require changing the code, try it by
   hand and leave it at that.

## Rules

- **Overhead comes second, right after statistics quality.** Minimising the
  overhead is the second goal, after the quality of the collected
  statistics. Analyse every execution path a change adds and cut it down,
  at least for the default `effort`.
- **Find contracts and invariants.** As defensive programming, check the
  state of the code with `Assert` at key points.
- **The extension is loaded dynamically.** Different versions of the
  extension may coexist at the same time in different databases.
