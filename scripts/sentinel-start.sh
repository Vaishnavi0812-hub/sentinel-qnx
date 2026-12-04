#!/bin/sh
# Runs ON THE QNX TARGET. Starts the supervisor (which starts every other
# component) and the gateway. Stop with: slay supervisor gateway
#
#   sentinel-start.sh [isolated|monolithic]
#
# Environment: SENTINEL_TOKEN (required, 8+ chars), REBOOT_S (default 15)
# SPDX-License-Identifier: MIT
DIR=$(dirname "$0")
MODE=${1:-isolated}
: "${SENTINEL_TOKEN:?set SENTINEL_TOKEN (8+ characters) - the dashboard must use the same value}"

slay -f supervisor gateway hog >/dev/null 2>&1
sleep 1

"$DIR/supervisor" -m "$MODE" -r "${REBOOT_S:-15}" -b "$DIR" > /tmp/sentinel-supervisor.log 2>&1 &
sleep 1
SENTINEL_TOKEN="$SENTINEL_TOKEN" "$DIR/gateway" -b "$DIR" > /tmp/sentinel-gateway.log 2>&1 &
sleep 1

echo "Sentinel running ($MODE). Logs: /tmp/sentinel-*.log"
"$DIR/faultctl" status
