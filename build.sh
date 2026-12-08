#!/usr/bin/env bash
set -Eeuo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
IMAGE_NAME="eagleos-builder:0.2.0"
JOBS="${JOBS:-2}"

if command -v podman >/dev/null 2>&1; then
    ENGINE=podman
elif command -v docker >/dev/null 2>&1; then
    ENGINE=docker
else
    echo "Install Podman or Docker first. On Fedora, Podman is available via: sudo dnf install podman" >&2
    exit 1
fi

echo "==> Building EagleOS build container with $ENGINE"
"$ENGINE" build -t "$IMAGE_NAME" -f "$ROOT/Containerfile" "$ROOT"

if [[ "$ENGINE" == podman ]]; then
    exec "$ENGINE" run --rm --userns=keep-id \
        -v "$ROOT:/work:Z" \
        -e JOBS="$JOBS" \
        "$IMAGE_NAME"
else
    exec "$ENGINE" run --rm --user "$(id -u):$(id -g)" \
        -v "$ROOT:/work" \
        -e JOBS="$JOBS" \
        -e HOME=/work/.cache/home \
        "$IMAGE_NAME"
fi
