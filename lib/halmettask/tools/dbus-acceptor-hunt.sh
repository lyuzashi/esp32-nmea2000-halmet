#!/usr/bin/env bash
# HALMET host-side acceptor hunt (halmet-owned, ground rule 2.1).
# Run ON THE UBUNTU HOST:  sudo bash dbus-acceptor-hunt.sh
#
# Mystery being hunted: the dev container's connect() to
# /run/dbus/system_bus_socket SUCCEEDS (handshake completes), but the first
# write gets ECONNRESET. Inside the container, a peer-side socket entry
# (st=03, path=/run/dbus/system_bus_socket) appears in the CONTAINER's
# /proc/net/unix with NO holder in the container's /proc. The stale socket
# file (inode 1711) has no fd holder anywhere on the host.
#
# This script answers, all on the host, no timing coordination needed:
#   1. who/what is pid 4618 (the stray dbus-daemon on "/var/run/..." string)?
#   2. which container netns (if any) holds system_bus listeners?
#   3. while connects are triggered FROM INSIDE the container (docker exec),
#      does the HOST netns unix table gain entries - and if so, which process
#      holds them (root-level fd scan)?
set -u
CONTAINER="${CONTAINER:-esp32-cline-env}"
NODEBIN=/app/code-server/lib/node
CONNECT_JS='const net=require("net");const s=net.connect("/run/dbus/system_bus_socket");s.on("connect",()=>{console.log("connected-ok");setTimeout(()=>{s.destroy();process.exit(0)},2500)});s.on("error",e=>{console.log("err:"+(e.code||e.message));process.exit(1)});setTimeout(()=>{console.log("timeout");process.exit(2)},6000);'

echo "================ 1. pid 4618 identity ================"
ps -fp 4618 2>/dev/null || echo "(pid 4618 not running)"
sudo tr '\0' ' ' < /proc/4618/cmdline 2>/dev/null; echo
sudo head -2 /proc/4618/cgroup 2>/dev/null
echo "4618 netns : $(sudo readlink /proc/4618/ns/net 2>/dev/null)"
echo "4618 pidns : $(sudo readlink /proc/4618/ns/pid 2>/dev/null)"
echo "host-init netns: $(sudo readlink /proc/1/ns/net 2>/dev/null)"
sudo readlink /proc/4618/exe 2>/dev/null

echo "================ 2. system_bus listeners per container netns ================"
for id in $(docker ps -q); do
    name=$(docker inspect -f '{{.Name}}' "$id" | tr -d '/')
    pid=$(docker inspect -f '{{.State.Pid}}' "$id")
    hits=$(sudo nsenter -t "$pid" -n cat /proc/net/unix 2>/dev/null | grep 'system_bus')
    if [ -n "$hits" ]; then
        echo "--- $name (pid $pid):"
        echo "$hits" | head -4
    fi
done
echo "(host netns for comparison:)"
grep 'system_bus' /proc/net/unix | head -4

echo "================ 3. watch host table during container-side connects ================"
cp /proc/net/unix /tmp/.dbushunt.before
for i in 1 2 3; do
    docker exec "$CONTAINER" "$NODEBIN" -e "$CONNECT_JS" 2>&1 | sed "s/^/  connect$i: /"
    sleep 1
done
cp /proc/net/unix /tmp/.dbushunt.after
echo "-- host-netns diff during connects:"
diff /tmp/.dbushunt.before /tmp/.dbushunt.after | grep '^>' || echo "(no new host-netns entries - acceptor is NOT in the host netns)"

echo "-- holders of any new host-netns inodes (root scan):"
NEW=$(diff /tmp/.dbushunt.before /tmp/.dbushunt.after | grep '^>' | sed 's/^> *//' | awk '{print $7}' | sort -u)
if [ -z "$NEW" ]; then echo "(none)"; fi
for ino in $NEW; do
    echo "inode $ino:"
    sudo find /proc/[0-9]*/fd -lname "socket:\[$ino\]" 2>/dev/null | while read -r f; do
        p=${f%/fd/*}; pid=${p#/proc/}
        echo "  HOLDER pid=$pid comm=$(cat /proc/$pid/comm 2>/dev/null) cmd=$(sudo tr '\0' ' ' < /proc/$pid/cmdline 2>/dev/null | head -c 110)"
    done
done
rm -f /tmp/.dbushunt.before /tmp/.dbushunt.after

echo "================ 4. current path state ================"
stat -c 'inode=%i dev=%D mode=%A %n' /run/dbus/system_bus_socket 2>&1
sudo ss -xlp 2>/dev/null | grep 'system_bus_socket'
echo "================ DONE ================"