# Build and validation status — EagleOS v0.10.0 (Final Release)

- **Kernel (`kernel.elf`):** Compiled cleanly in both `debug` and `release` modes (`-Wall -Wextra -Wshadow -Wconversion -Werror`, zero unresolved symbols, zero SSE/x87).
- **Networking Stack:** Dual NIC drivers (`kernel/drivers/virtio_net.c` + dedicated `kernel/drivers/e1000e.c` for QEMU `82574L` `8086:10D3` and PCH `I219-LM` `8086:15D7`), Ethernet II, ARP, IPv4, ICMP, UDP, TCP (`SOCK_STREAM`), unified `AF_UNIX` + `AF_INET` socket router, and `SYS_POLL` wakeup.
- **ACPI Power Management & Cooked TTY:** FADT + DSDT `_S5` `acpi_poweroff()` powering `SYSCTL_POWEROFF` (`shutdown`/`poweroff` in `/bin/sh` and graceful teardown in `eagled`); full POSIX cooked TTY mode (`ISIG | ICANON | ECHO`) with canonical Backspace and `Ctrl+D` EOF.
- **Native Ring 3 & `mlibc` Userland:** `libeagle.a`, all 16 native binaries (16-suite `/bin/abitest`, `/bin/ifconfig`, `/bin/ping`, `/bin/sh`), plus dynamic `/bin/eagled`, `/bin/eaglectl`, `/bin/dhcpc`, `/bin/nslookup`, `/bin/fetch`, `/bin/pkg` (with fixed snapshot `rm_rf()`), and `scripts/build-repo.sh`.
