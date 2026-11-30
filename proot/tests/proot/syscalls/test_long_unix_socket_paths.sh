#!/usr/bin/env bash
set -euo pipefail

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
TMPDIR=${TMPDIR:-/tmp}
PROOT=${PROOT:-$ROOT/src/proot}
PYTHON=${PYTHON:-python3}
WORK=$(mktemp -d "$TMPDIR/proot-long-unix.XXXXXX")
trap 'rm -rf -- "$WORK"' EXIT INT TERM

if [[ ! -x "$PROOT" ]]; then
	printf 'SKIP: proot is unavailable at %s\n' "$PROOT"
	exit 0
fi

LONG_DIR="$WORK/$(printf '%070d' 0 | tr 0 a)"
mkdir "$LONG_DIR"
LONG_DIR="$LONG_DIR/$(printf '%070d' 0 | tr 0 b)"
mkdir "$LONG_DIR"
test "${#LONG_DIR}" -gt 108

TMPDIR="$TMPDIR" env -u PROOT_TMP_DIR "$PROOT" -r / \
	-b "$LONG_DIR:/socketdir" "$PYTHON" -c '
import os
import socket

server_path = "/socketdir/server"
client_path = "/socketdir/client"

server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
server.bind(server_path)
server.listen(1)
assert server.getsockname() == server_path
client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
client.connect(server_path)
peer, _ = server.accept()
peer.sendall(b"stream-ok")
assert client.recv(32) == b"stream-ok"
client.close()
peer.close()
server.close()
os.unlink(server_path)

server = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
client = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
server.bind(server_path)
client.bind(client_path)
client.sendto(b"ping", server_path)
payload, source = server.recvfrom(32)
assert payload == b"ping" and source == client_path, (payload, source)
server.sendto(b"pong", source)
payload, source = client.recvfrom(32)
assert payload == b"pong" and source == server_path, (payload, source)
server.close()
client.close()
print("LONG_UNIX_PATHS_OK")
'

test -S "$LONG_DIR/server"
printf 'PASS: long UNIX socket paths bind, connect, and translate message sources\n'
