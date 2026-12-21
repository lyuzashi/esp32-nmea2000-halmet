#!/usr/bin/env python3
"""FALLBACK (zero-dependency) HALMET dev relay: byte pump between the dev
container's socket and the host system bus.

NOTE: the preferred solution is xdg-dbus-proxy - halmet-dbus-relay.service
now runs it filtered to org.bluez. This script is kept only as a fallback for
hosts where xdg-dbus-proxy is unavailable, and it grants FULL bus access (no
policy filtering), so prefer xdg-dbus-proxy whenever possible.

Runs ON THE HOST as the dev user (the uid must match the container's uid so
D-Bus EXTERNAL auth peer-credential checks line up: the container client
claims its uid, the real bus verifies it against the relay's SO_PEERCRED).
Listens on a unix socket inside a directory bind-mounted into the dev
container and forwards each connection byte-for-byte to the real system bus
via the /run/... path string (the registration the real dbus-daemon owns).

Why a relay: the container's direct cross-netns connects to the bus path are
answered by a stray/unknown acceptor that RSTs on write. This relay gives the
container a fresh, healthy, dedicated rendezvous - the same pattern as a
docker.sock mount - without host networking, capabilities, or new TCP
exposure. The container ends up with exactly the bus identity it would have
via a direct mount (same uid), nothing more.

Install: see halmet-dbus-relay.service (same directory) for the unit file and
setup steps. Python 3 stdlib only.
"""
import os
import socket
import sys
import threading

LISTEN = "/var/lib/halmet-dbus/system_bus.sock"
UPSTREAM = "/run/dbus/system_bus_socket"  # the string the real dbus-daemon owns


def pump(src, dst):
    """Copy bytes until EOF/error, then half-close dst."""
    try:
        while True:
            data = src.recv(65536)
            if not data:
                break
            dst.sendall(data)
    except OSError:
        pass
    finally:
        try:
            dst.shutdown(socket.SHUT_WR)
        except OSError:
            pass


def handle(conn):
    try:
        up = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        up.connect(UPSTREAM)
    except OSError as e:
        print("upstream connect failed: %s" % e, file=sys.stderr, flush=True)
        try:
            conn.close()
        except OSError:
            pass
        return
    t = threading.Thread(target=pump, args=(conn, up), daemon=True)
    t.start()
    pump(up, conn)
    for s in (conn, up):
        try:
            s.close()
        except OSError:
            pass


def main():
    try:
        os.unlink(LISTEN)
    except FileNotFoundError:
        pass
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        srv.bind(LISTEN)
    except OSError as e:
        print("bind %s failed: %s (directory present and owned by this user?)"
              % (LISTEN, e), file=sys.stderr, flush=True)
        sys.exit(1)
    # Owner-only: the dev uid, which is the same uid the container runs as.
    os.chmod(LISTEN, 0o600)
    srv.listen(64)
    print("halmet-dbus-relay: %s -> %s" % (LISTEN, UPSTREAM), flush=True)
    while True:
        try:
            conn, _ = srv.accept()
        except OSError as e:
            print("accept failed: %s" % e, file=sys.stderr, flush=True)
            continue
        threading.Thread(target=handle, args=(conn,), daemon=True).start()


if __name__ == "__main__":
    main()