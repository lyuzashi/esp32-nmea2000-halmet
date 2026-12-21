# HALMET dbus-proxy sidecar image.
#
# Runs xdg-dbus-proxy (Flatpak's FILTERING D-Bus proxy) as a minimal container
# so the esp32-cline-env dev container gets bluetooth access (org.bluez ONLY)
# to the host system bus - without host-networking the dev container, without
# capabilities, and WITHOUT modifying the host (no apt install, no systemd
# unit; the host only provides one directory for the shared socket).
#
# The sidecar itself uses network_mode: host. That is the only way a container
# can reach the host system bus the same way host processes do: the dev
# container's own netns + bind-mounted /run/dbus hits an unresolved cross-netns
# RST problem (connect succeeds, write dies - acceptor never identified; see
# plan.md). Exposure here is minimal and NOT comparable to host-networking the
# dev container: this image binds ZERO tcp ports. It only (a) connects to
# /run/dbus/system_bus_socket and (b) listens on one unix socket in the shared
# volume. Its security profile equals the host systemd-unit alternative
# (../halmet-dbus-relay.service): same proxy, same uid, same org.bluez filter -
# the container just adds filesystem isolation and removes the host change.
#
# Build:
#   docker build -t halmet-dbus-proxy \
#     /path/to/esp32-nmea2000-halmet/lib/halmettask/tools/dbus-proxy-sidecar
# Setup + compose snippet: see README.md in this directory.
#
# If debian:bookworm-slim lacks the package, switch the FROM to
# debian:trixie-slim (xdg-dbus-proxy is packaged in Debian; flatpak dep).
FROM debian:bookworm-slim
RUN apt-get update \
 && apt-get install -y --no-install-recommends xdg-dbus-proxy \
 && rm -rf /var/lib/apt/lists/*
# uid 1000 = the dev container's uid. D-Bus EXTERNAL auth requires the proxy's
# uid to match the client's claimed uid (the bus checks SO_PEERCRED), so the
# sidecar must run as the same uid the dev container runs as.
USER 1000:1000
# ADDRESS PATH, then proxy options (man page: options after ADDRESS apply to it).
# --filter enables policy; default policy allows only the bus itself + the
# client's own unique id; --talk=org.bluez adds bluetoothd (TALK implies SEE
# and covers the broadcast signals BLE notifications need).
ENTRYPOINT ["xdg-dbus-proxy", \
  "unix:path=/run/dbus/system_bus_socket", \
  "/var/lib/halmet-dbus/system_bus.sock", \
  "--filter", "--log", "--talk=org.bluez"]