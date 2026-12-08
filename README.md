# EagleOS v0.7.0

EagleOS is an experimental, freestanding x86-64 Unix-like operating system
targeting POSIX.1-2024 source compatibility (Path A: native kernel + `mlibc`).

## Highlights in v0.7.0

- **Persistent Storage:** PCI bus enumeration (`pci`/`lspci`), VirtIO-blk block driver (`/dev/vda`), VFS mount table (`/` RAMFS, `/dev` devfs, `/mnt` ext2), and a full read/write `ext2` driver with POSIX hardlinks (`/bin/ln`) verified by `e2fsck -fn`.
- **Instant Bare-Metal Scrolling:** RAM shadow framebuffer backbuffer eliminates slow uncached VRAM reads on real Intel laptop displays.
- **Shell & Coreutils Fixes:** Piped `ls` now automatically switches to one-entry-per-line (`-1`) when stdout is not a TTY, and `Ctrl+C` (`SIGINT`) cleanly interrupts foreground commands.

## Build & Run on Fedora

```sh
sudo dnf install gcc make binutils qemu-system-x86 edk2-ovmf xorriso e2fsprogs
make clean
make
make check
make run
```

`make run` automatically creates a persistent 16 MiB `ext2` disk image at `build/disk.img` (mounted at `/mnt` inside EagleOS). Files written inside `/mnt` persist across `reboot` and can be inspected on Fedora with `e2fsck -fn build/disk.img` or `debugfs`.

Optional **Fira Code** console font on Fedora:

```sh
sudo dnf install fira-code-fonts python3-pillow
make font && make clean && make && make run
```
