# EagleOS v0.9.0 Dynamic Ports (`ports/`)

Reproducible cross-compilation recipes targeting `x86_64-eagleos` dynamic
linking (`/lib/ld.so` + `/lib/libc.so`).

## Available Ports

| Port | Output Location | Notes |
|---|---|---|
| `toybox` | `initramfs/bin/toybox` | 35-applet dynamic Toybox (`ls`, `grep`, `sed`, `mv`, `tr`, `date`, `env`, `xargs`, ...) |
| `lua` | `diskfs/bin/lua` | Dynamic Lua 5.4.7 linked against `libc.so` + `libm.so` |
| `kilo` | `diskfs/bin/kilo` | Minimal terminal text editor (dynamic PIE, ~25 KB) |
| `dash` | `diskfs/bin/dash` | POSIX `/bin/sh`-compatible shell (dynamic PIE) |
| `tcc` | `diskfs/bin/tcc` + `diskfs/usr/` | Tiny C Compiler + full native C SDK (`/mnt/usr/{include,lib}`) for self-hosting C compilation on EagleOS |

## Build Everything

```sh
make ports
rm -f build/disk.img
make disk && make && make check && make run-ahci
```

## Build Individual Ports

```sh
./ports/build-ports.sh toybox lua tcc
```

Downloaded tarballs and temporary build trees are cached in `ports/.cache/`
(ignored by release packaging).
