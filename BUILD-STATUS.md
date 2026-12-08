# Build and validation status — EagleOS v0.10.1

- **Kernel (`kernel.elf`):** Compiled cleanly in both `debug` and `release` modes (`-Wall -Wextra -Wshadow -Wconversion -Werror`, zero unresolved symbols, zero SSE/x87).
- **Native Ring 3 Userland:** `libeagle.a` and all 16 native binaries compiled cleanly with `-Werror` and zero unresolved symbols.
- **Upgraded `/bin/pkg` (`v0.10.1`):** Compiled with `-O2 -Wall -Wextra -Werror` and passed full host E2E tests covering multi-install, reverse-dependency protection on `pkg remove`, multi-remove in any order, `pkg upgrade` (all + targeted + local `.pkg`), numeric semver (`1.10.0 > 1.2.0`), stale-file pruning on CLI upgrades, and atomic backup/swap on `.app` upgrades.
- **Repository Builder (`scripts/build-repo.sh`):** Supports `DEMO_VER=1.1.0 make repo` for live QEMU upgrade verification.
