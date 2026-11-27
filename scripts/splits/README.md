# Large-file splits

`scripts/split_unity.py PLAN.json` cuts a big C file into consecutive pieces (`*.inc`) that the main file `#include`s in place
(one translation unit, identical code). The plans here record the cuts that were made (first function of each piece).

* `scripts/verify_unity.py REV PATH` - expanded text equals the original at REV (modulo blank lines and generated markers).
* `scripts/port_patch.sh PLAN BASE WORK` - re-apply your edits to the old single-file layout (BASE..WORK) onto the split layout.
* `scripts/elf-func-diff.py A.elf B.elf` - per-function equivalence of two builds (build-id stripped, `__LINE__`/label noise classified).
* `tests/_src.read_source(root, path)` - test helper that returns the expanded text.

All retained plans in this directory have been applied. Decoder and translator
plans were removed with the retired userspace execution backend; native CPU
execution uses neither decoder libraries nor generated decoder tables.
Historical shared-kernel probe measurements are retained under
`artifacts/k7-shared-kernel-history/`; their executable producers are retired.
