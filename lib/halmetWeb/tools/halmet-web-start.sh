#!/usr/bin/env bash
#
# Start the HALMET web dev server detached (idempotent).
#
# Safe to run as root (drops to abc via s6-setuidgid so the server and any pio
# subprocess own their files) or as abc. Called:
#   - at boot by /custom-cont-init.d/98-halmet-web.sh
#   - manually for immediate use:  lib/halmetWeb/tools/halmet-web-start.sh
#
# It does NOT block: the server runs in a new session (setsid) under a
# restart-on-crash supervisor (halmet-web-run.sh), logging to $HALMET_WEB_LOG.
#
# Env:
#   HALMET_WEB_PORT   port to serve on            (default 4174)
#   HALMET_WEB_BOARD  board IP for the API proxy  (default "none" = BLE mode)
#   HALMET_WEB_LOG    log file                    (default /config/data/logs/halmet-web.log)
#
set -u

# Explicit PATH so node, setsid, s6-setuidgid and pio are all findable no
# matter how minimal the boot environment is. /command holds the s6 tools,
# /config/.venv/bin holds pio (used by the dev server's config regen).
export PATH="/config/.venv/bin:/usr/local/bin:/usr/bin:/bin:/command:${PATH:-}"

REPO="/config/workspace/esp32-nmea2000-halmet"
RUN="$REPO/lib/halmetWeb/tools/halmet-web-run.sh"
PORT="${HALMET_WEB_PORT:-4174}"
BOARD="${HALMET_WEB_BOARD:-none}"
LOG="${HALMET_WEB_LOG:-/config/data/logs/halmet-web.log}"
export HALMET_WEB_PORT="$PORT" HALMET_WEB_BOARD="$BOARD"

# Already listening on the port? Then it's up - do nothing (idempotent).
if (exec 3<>"/dev/tcp/127.0.0.1/$PORT") 2>/dev/null; then
    echo "halmet-web already running on :$PORT"
    exit 0
fi

# Drop to abc when root so file ownership stays correct.
if [ "$(id -u)" = "0" ]; then SU="s6-setuidgid abc"; else SU=""; fi

mkdir -p "$(dirname "$LOG")"
chmod +x "$RUN" 2>/dev/null || true

# Detach: new session (setsid), stdio -> log, stdin </dev/null, backgrounded.
# Survives this script exiting and the controlling shell going away.
$SU setsid bash "$RUN" >>"$LOG" 2>&1 </dev/null &

echo "halmet-web starting on :$PORT (board=$BOARD, log: $LOG)"