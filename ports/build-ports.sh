#!/usr/bin/env bash
set -euo pipefail

# Build reproducible dynamic ports for EagleOS v0.21.1.
# Usage:
#   ./ports/build-ports.sh                     # Build all ports (toybox, lua, kilo, dash, tcc, mbedtls, quickjs)
#   ./ports/build-ports.sh toybox lua tcc      # Build selected ports only

PORTS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [ $# -eq 0 ] || [ "$1" = "all" ]; then
    PORTS=(toybox lua kilo dash tcc mbedtls quickjs)
else
    PORTS=("$@")
fi

for port in "${PORTS[@]}"; do
    script="${PORTS_DIR}/${port}.sh"
    if [ ! -x "${script}" ]; then
        echo "Error: unknown port '${port}' (expected ${script})" >&2
        exit 1
    fi
    "${script}"
done

echo ""
echo "Selected EagleOS ports built successfully!"
echo "Rebuild the 32 MiB ext2 disk image and initramfs, then boot:"
echo "  rm -f build/disk.img && make disk && make && make check && make run-ahci"
