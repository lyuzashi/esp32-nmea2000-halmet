#!/usr/bin/env bash
# HALMET host-side diagnostic: system-bus + bluetooth visibility for the dev
# container (halmet-owned, ground rule 2.1).
#
# Run ON THE UBUNTU HOST (not in the container):  sudo bash dbus-host-diag.sh
#
# Background: the dev container sees /run/dbus bind-mounted from the host.
# connect() to /var/run/dbus/system_bus_socket succeeds, but every first
# write gets ECONNRESET with zero bytes received (accept-then-close pattern).
# The listener is NOT in the container's netns (absent from its
# /proc/net/unix). This script answers, on the host side:
#   - is the host's own dbus healthy (sections 1-3)?
#   - who listens on the socket path, and in which netns (section 4)?
#   - is it systemd socket-activated with a failing spawn (sections 4-6)?
#   - do non-root host users have bus access (section 9)?
#   - any LSM denials or sidecar containers (sections 7-8)?
# The container-side socket was: inode=1711 dev=0,26 (compare section 4!).

set -u
S=""
if [ "$(id -u)" != "0" ]; then
    S="sudo"
    echo "(running without root - privileged sections will use sudo and may prompt)"
fi

echo "================ 0. WHERE AM I ================"
echo "host: $(hostname)   date: $(date)   kernel: $(uname -r)"
echo "container-side expectation: socket inode=1711 dev=0,26 birth=Nov-5 08:49"

echo "================ 1. UNITS ================"
$S systemctl is-active dbus dbus.socket bluetooth 2>&1
$S systemctl status dbus.socket --no-pager 2>&1 | head -12

echo "================ 2. BUS LIST (as root) ================"
if command -v busctl >/dev/null 2>&1; then
    $S busctl --system list 2>&1 | head -20
else
    $S dbus-send --system --print-reply --dest=org.freedesktop.DBus \
        /org/freedesktop/DBus org.freedesktop.DBus.ListNames 2>&1 | head -20
fi
echo "(empty/error here means the HOST bus itself is broken - restart dbus)"

echo "================ 3. BLUEZ ADAPTER ================"
if command -v busctl >/dev/null 2>&1; then
    $S busctl --system tree org.bluez 2>&1 | head -12
    $S busctl --system get-property org.bluez /org/bluez/hci0 org.bluez.Adapter1 Powered 2>&1
fi
rfkill list 2>&1 | head -8

echo "================ 4. LISTENER ON THE SOCKET ================"
stat -c 'inode=%i dev=%D mode=%A %n' /run/dbus/system_bus_socket 2>&1
echo "-- ss -xlp (host netns) --"
$S ss -xlp 2>/dev/null | grep -E 'system_bus|dbus'
echo "-- lsof --"
$S lsof /run/dbus/system_bus_socket 2>/dev/null
echo "(if BOTH printed nothing: no listener in the host netns - the accepting"
echo " process lives in ANOTHER container's netns sharing this tmpfs; check 8)"
echo "(if inode != 1711: the container is mounted from a stale/wrong path)"

echo "================ 5. SOCKET ACTIVATION ================"
$S systemctl cat dbus.socket 2>&1 | head -18

echo "================ 6. LOGS (dbus + bluetooth, this boot) ================"
$S journalctl -u dbus -u dbus.socket -u bluetooth -b --no-pager 2>&1 | tail -20

echo "================ 7. LSM DENIALS ================"
$S dmesg 2>/dev/null | grep -iE 'apparmor|DENIED' | tail -8

echo "================ 8. CONTAINERS ================"
docker ps -a --format '{{.Names}}  {{.Status}}  {{.Image}}' 2>&1 | head -15
echo "(a crashed/unhealthy sidecar here that shares /run/dbus = the RST source)"

echo "================ 9. NON-ROOT BUS TEST ================"
U="${SUDO_USER:-${USER:-$(id -un)}}"
if command -v busctl >/dev/null 2>&1; then
    echo "user under test: $U"
    # NOTE: do NOT use "$S -u ..." - when running under sudo $S is empty and
    # the line degenerates to "-u user cmd" (command not found).
    if [ "$(id -u)" = "0" ]; then
        runuser -u "$U" -- busctl --system list 2>&1 | head -4
    else
        $S runuser -u "$U" -- busctl --system list 2>&1 | head -4
    fi
fi

echo "================ DONE ================"
echo "Re-verify from the container afterwards: task 'HALMET: verify dbus bluetooth bridge'"