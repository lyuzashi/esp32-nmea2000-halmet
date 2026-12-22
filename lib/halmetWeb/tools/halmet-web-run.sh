#!/usr/bin/env bash
#
# Supervisor for the HALMET web dev server (the hosted web UI + BLE OTA page).
#
# Runs the dev server in the foreground and restarts it if it exits, with a
# longer backoff after a quick crash so a bad build/port can't spin forever.
# Started DETACHED by halmet-web-start.sh (new session, stdio -> log), which is
# itself invoked at boot by /custom-cont-init.d/98-halmet-web.sh.
#
# Env:
#   HALMET_WEB_PORT   port to serve on           (default 4174)
#   HALMET_WEB_BOARD  board IP for the API proxy (default "none" = BLE mode)
#
set -u

REPO="/config/workspace/esp32-nmea2000-halmet"
SERVER="$REPO/lib/halmetWeb/halmet-dev-server.js"
PORT="${HALMET_WEB_PORT:-4174}"
BOARD="${HALMET_WEB_BOARD:-none}"

cd "$REPO/lib/halmetWeb" || exit 1

# Stop cleanly on shutdown instead of restarting the server.
trap 'echo "[$(date -Is)] halmet-web supervisor stopping"; exit 0' TERM INT

while true; do
    start=$(date +%s)
    node "$SERVER" "$BOARD" "$PORT"
    code=$?
    ran=$(( $(date +%s) - start ))
    if [ "$ran" -lt 5 ]; then
        echo "[$(date -Is)] halmet-web exited quickly (code $code after ${ran}s); backoff 10s"
        sleep 10
    else
        echo "[$(date -Is)] halmet-web exited (code $code); restart in 2s"
        sleep 2
    fi
done