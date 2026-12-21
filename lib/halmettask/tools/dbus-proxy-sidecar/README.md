# HALMET dbus-proxy sidecar

Containerized `xdg-dbus-proxy`: gives the `esp32-cline-env` dev container
**org.bluez-only** access to the host system bus (and thus bluetoothd) without
host-networking the dev container, without capabilities, and without touching
the host beyond one directory.

## Why a sidecar, and why IT uses host networking

The dev container's own netns + a bind-mounted `/run/dbus` does **not** work:
connects to the bus path succeed but the first write gets RST by an acceptor
we never identified (see `plan.md` acceptor-hunt findings). A process in the
**host netns** reaches the bus the proven way (host-local, like `busctl` /
cockpit do). So whichever packaging you pick - host systemd unit
(`../halmet-dbus-relay.service`) or this sidecar - the proxy process itself
runs with host-netns access.

**The exposure is not comparable to host-networking the dev container.** This
sidecar:
- binds **zero TCP ports** (no inbound surface at all),
- runs one process (`xdg-dbus-proxy`), nothing else,
- connects only to `/run/dbus/system_bus_socket`,
- listens only on one unix socket in the shared volume,
- runs as uid 1000 with the `org.bluez`-only policy filter.

Its security profile is **identical** to the host systemd unit (same proxy,
same uid, same filter, same netns). The container adds filesystem isolation
(minimal debian-slim rootfs vs the host's) and removes the host modification
(no `apt install`, no systemd unit on the host). If host-networking the dev
container was the concern, this is a different order of magnitude.

## Build

```bash
docker build -t halmet-dbus-proxy \
  /path/to/esp32-nmea2000-halmet/lib/halmettask/tools/dbus-proxy-sidecar
```

## Host prerequisite (one-time; no apt, no systemd)

```bash
sudo mkdir -p /var/lib/halmet-dbus
sudo chown 1000:1000 /var/lib/halmet-dbus     # uid must match the dev container
sudo chmod 700 /var/lib/halmet-dbus
```

(If `/config` on the host is a ben-owned directory, you can put the socket
dir there instead and skip sudo entirely - just point both mounts at it.)

## Compose

```yaml
services:
  halmet-dbus-proxy:
    image: halmet-dbus-proxy
    network_mode: host            # see README: only way to reach the host bus
    user: "1000:1000"
    security_opt:
      - apparmor:unconfined       # so AppArmor can't block the proxy's unix
                                  # socket bind/listen/accept/connect (the dev
                                  # container runs unconfined too; the proxy is
                                  # already sandboxed by image/uid/filter/no-ports)
    volumes:
      - /var/lib/halmet-dbus:/var/lib/halmet-dbus
      - /run/dbus:/run/dbus:ro    # read-only: connect to the bus socket
    restart: unless-stopped

  esp32-cline-env:
    volumes:
      # REPLACE the old bus bind:
      #   - /var/run/dbus:/var/run/dbus
      # WITH:
      - /var/lib/halmet-dbus:/var/lib/halmet-dbus
      # keep group_add, ATTACHED_DEVICES_PERMS, devices as-is
```

```bash
docker compose up -d
```

## Verify

From inside `esp32-cline-env`:

```bash
node lib/halmettask/tools/dbus-bt-verify.js
```

It auto-detects `/var/lib/halmet-dbus/system_bus.sock`; expect `5/5 passed,
exit 0`. (Proves AUTH -> Hello -> org.bluez visible -> hci0 -> Powered. Full
bleak scan/connect testing comes with the Python bootstrap.)

## Zero-host-networking variant (UNTESTED - do not use yet)

If you want host networking nowhere: run the sidecar with its **own** netns +
a `/run/dbus` mount instead of `network_mode: host`. This only works if
cross-netns connects to the bus behave like the docker.sock pattern - which is
exactly what currently RSTs for unknown reasons. Prerequisite: run
`../dbus-acceptor-hunt.sh`, identify and remove the stray daemon (pid 4618),
then retry. Until that is proven, the host-netns sidecar (above) is the
reliable path.