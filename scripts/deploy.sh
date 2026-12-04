#!/usr/bin/env bash
# Build Sentinel with the QNX SDP and copy it to a running QNX 8.0 target.
#
#   scripts/deploy.sh                 # target IP from `mkqnximage --getip`
#   TARGET_IP=10.0.0.5 scripts/deploy.sh
#
# Environment:
#   QNX_SDP      SDP install dir             (default ~/qnx800)
#   QEMU_DIR     dir where mkqnximage --run was started (default ~/qnx800/images/qemu/qemu)
#   TARGET_IP    target address              (default: ask mkqnximage)
#   TARGET_USER  ssh user on the target      (default root)
#   TARGET_DIR   install dir on the target   (default /data/sentinel)
#   ARCH         x86_64 (QEMU) or aarch64le (Raspberry Pi 5)
#
# SPDX-License-Identifier: MIT
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
QNX_SDP="${QNX_SDP:-$HOME/qnx800}"
QEMU_DIR="${QEMU_DIR:-$QNX_SDP/images/qemu/qemu}"
TARGET_USER="${TARGET_USER:-root}"
TARGET_DIR="${TARGET_DIR:-/data/sentinel}"
ARCH="${ARCH:-x86_64}"

if [ -z "${QNX_HOST:-}" ]; then
  # shellcheck disable=SC1091
  source "$QNX_SDP/qnxsdp-env.sh" >/dev/null
fi

echo "==> building for $ARCH"
make -C "$ROOT/target" ARCH="$ARCH" -j"$(nproc)"

if [ -z "${TARGET_IP:-}" ]; then
  TARGET_IP="$(cd "$QEMU_DIR" && mkqnximage --getip 2>/dev/null | tail -n1 | tr -d '[:space:]')"
fi
[ -n "$TARGET_IP" ] || { echo "cannot determine target IP; set TARGET_IP" >&2; exit 1; }

SSH_OPTS=(-o StrictHostKeyChecking=accept-new -o ConnectTimeout=5)
echo "==> deploying to $TARGET_USER@$TARGET_IP:$TARGET_DIR"
ssh "${SSH_OPTS[@]}" "$TARGET_USER@$TARGET_IP" "mkdir -p $TARGET_DIR"
scp "${SSH_OPTS[@]}" -q "$ROOT/target/build/$ARCH"/* "$ROOT/scripts/sentinel-start.sh" "$TARGET_USER@$TARGET_IP:$TARGET_DIR/"
ssh "${SSH_OPTS[@]}" "$TARGET_USER@$TARGET_IP" "chmod +x $TARGET_DIR/*"
echo "==> done. Start it with:"
echo "    ssh $TARGET_USER@$TARGET_IP $TARGET_DIR/sentinel-start.sh"
echo "    SENTINEL_TARGET=$TARGET_IP:9000 SENTINEL_TOKEN=<token> node host/dashboard/server.js"
