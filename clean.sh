#!/usr/bin/env bash
set -Eeuo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
rm -rf "$ROOT/out"
if [[ "${1:-}" == "--all" ]]; then
    rm -rf "$ROOT/.cache"
    echo "Removed Buildroot output and downloaded source cache."
else
    echo "Removed Buildroot output. Downloaded sources remain in .cache/ for faster rebuilds."
    echo "Use ./clean.sh --all to remove the source cache too."
fi
