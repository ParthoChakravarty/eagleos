# Build and validation status

EagleOS v0.9.0-9.4 (kernel with VirtIO-blk + SATA AHCI, `libeagle.a`, 14 native
Ring 3 binaries, and dynamic `eagled` + `eaglectl`) compiled cleanly in both
`debug` and `release` modes with GCC (`-Wall -Wextra -Wshadow -Wconversion
-Werror`) producing zero warnings, zero unresolved symbols, and zero SSE/x87
instructions in `kernel.elf`.

Host-side integration tests compiled and ran `userland/eagled/eagled.c` and
`userland/eagled/eaglectl.c` end-to-end against `/etc/eagled.toml` over an
`AF_UNIX` control socket, verifying `status`, `start`, `stop`, `restart`,
`reload`, oneshot dependency ordering (`after`), and clean child reaping.
