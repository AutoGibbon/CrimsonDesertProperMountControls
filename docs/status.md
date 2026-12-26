# Status

Primes a fresh session to continue the work in progress. Keep a line only if that session would go wrong or lose time
without it. When work moves on, revise the whole file: replace outdated lines, don't append. Task state is in
[state/tasks.json](state/tasks.json), tests in [state/tests.json](state/tests.json), environment in
[state/environment.json](state/environment.json), and history in git.

## Focus

- **Boats:** the tester reaches a ship (`boats-reach-ship`). [boats/plan.md](boats/plan.md) says how, and what the
  sailing test after it checks.
- **Land mounts:** 1.4.2 is on Nexus, made for game 2.07 (`0x6B196C20`), where the exe dropped the RTTI that three
  vtable lookups used ([offsets.md](findings/offsets.md)); `release-1-4-2` in `tasks.json` has its evidence. The work
  waits on player reports and the next game update.

## Half done

Nothing.

## Gotchas

- **Game update:** when the session start check reports a changed exe, follow the `game-update` skill.
- **CDMW:** `../_shared/cdmw-src` is at `d297b3c` (0.12.0-alpha.11), the first release that reads `0x6B196C20`'s charts. weatherMod hasn't
  been checked on the new build or the new CDMW; the user does that from the weatherMod project.
- **Chart tools:** `tools/chart_node_branches.py` and `tools/chart_branches.py` don't know the `0x28E` or `0x290` logic tokens of
  `0x6B07E5E9` and `0x6B196C20` ([charts-and-braking.md](findings/charts-and-braking.md)), so they misread `AND`, `OR` and `NOT` on these
  builds until fixed the way `tools/check_charts.py` was.
- **Boats findings build:** [boats/static-findings.md](boats/static-findings.md) predates `0x6B07E5E9`; the game is now at `0x6B2386B5`. Re-check the
  addresses and chart tokens its predictions rely on before `boats-sail-1`.
- **Extracts:** the ones in `scratch/out/` that the session start check lists predate the current build. Regenerate
  them with `tools/` before relying on them.
