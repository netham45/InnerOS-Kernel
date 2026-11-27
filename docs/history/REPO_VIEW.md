# REPO_VIEW

Project state and tracked issues (repo-visible; not rules — rules live in REPO_RULES.md)

## Tracked issues (no action until the user says so)

- **Ubuntu boot regression since WP6** (recorded 2026-10-24; user: "unexpected but I think very unlikely to be cache and out of scope for the current task. Track it but don't act on it yet.")

  |Milestone (guest s)|Pre-W0 baseline `7a0183b`|Cold now|Warm now|
  |---|---|---|---|
  |systemd banner|2.54|90.69|32.71|
  |Hostname set|2.70|117.39|43.50|
  |Linux calls in 390 s|311,860|5,273|5,634|

  - Both current runs fail at "Failed to fork off sandboxing environment for executing generators: Protocol error", then "Freezing execution" (cold 346 s, warm 227 s). The baseline instead started journald at 73 s and reached network.target at 324 s.
  - The warm cache hit rate is 99.3%, so the cache is unlikely to be the cause.
  - Evidence: `artifacts/ps5/20261024T041425Z-ubuntu-init/04-payload-log.stdout` (cold), `artifacts/ps5/20261024T042133Z-ubuntu-init/04-payload-log.stdout` (warm), `artifacts/ps5/20261023T150647Z-ubuntu-init/04-payload-log.stdout` (baseline).
  - The regression first appeared at WP6 (about 4,300 calls in 263 s).
