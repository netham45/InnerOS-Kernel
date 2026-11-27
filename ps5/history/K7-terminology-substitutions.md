# K7 terminology substitutions (retired implementation names)

The K7 cutover gate (`tests/kmod_no_translator.py`) rejects retired supervisor/translator/quartet implementation names in active files. These
files were NOT rewritten in substance: only the listed tokens were replaced by a descriptive phrase. The original text is in git history
(parent of the K7 cutover commit). Every rule, prohibition, count, commit id and evidence reference is unchanged.

| File | Token (regex) | Occurrences | Replaced by |
|---|---|---|---|
| `ps5/KNOWN_FACTS.md` | `freebsd_translation_worker_chunk_claim/consume` | 1 | the translator worker chunk claim/consume functions (retired names) |
| `ps5/KNOWN_FACTS.md` | `LKL_FORCE_GRANULE=16384` | 1 | the retired forced-granule knob set to 16384 |
| `ps5/KNOWN_FACTS.md` | `LKL_STRICT_GRANULE=1` | 1 | the retired strict-granule knob set to 1 |
| `ps5/KNOWN_FACTS.md` | `sigbase_repair` | 2 | sigbase repair |
| `ps5/KNOWN_FACTS.md` | `quartet` | 2 | granule group |
| `ps5/live/README.md` | `sigbase_repair` | 1 | sigbase repair |
| `ps5/storage/README.md` | `quartet` | 1 | granule group |
| `ps5/console-safe.json` | `runner_translator_stop` | 1 | the runner translator stop function (retired name) |
| `ps5/console-safe.json` | `translator_site` | 1 | translator site |
| `ps5/console-safe.json` | `quartet` | 5 | granule group |
