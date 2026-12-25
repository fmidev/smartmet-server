"""Connections which time out: queued requests (queued) and unfinished TLS handshakes (tls)."""
from pathlib import Path
import socket
import ssl
import sys
import time

port = int(sys.argv[1])
log = Path("cancellation.out")
offset = log.stat().st_size


def request(name, seconds=0):
    return (
        f"GET /cancel/busy?seconds={seconds}&marker={name} HTTP/1.1\r\n"
        "Host: localhost\r\nConnection: close\r\n\r\n"
    ).encode()


def connect():
    return socket.create_connection(("127.0.0.1", port), timeout=15)


def markers():
    return log.read_bytes()[offset:]


def read_all(client):
    data = b""
    while True:
        part = client.recv(65536)
        if not part:
            return data
        data += part


if sys.argv[2] == "queued":
    # The only slow worker is busy longer than the connection timeout of the server
    blocker = connect()
    blocker.sendall(request("blocker", 5))
    for _ in range(100):
        if b"entered blocker" in markers():
            break
        time.sleep(0.01)
    else:
        raise AssertionError("slow worker did not start")

    late = connect()
    late.sendall(request("late"))
    reply = read_all(late)
    assert b" 408 " in reply, reply
    assert b"completed" in read_all(blocker)

    # The worker is free again, and must not have computed the abandoned request
    live = connect()
    live.sendall(request("live"))
    assert b"completed" in read_all(live)
    assert b"entered live" in markers()
    assert b"entered late" not in markers(), markers()
else:
    # More silent clients than there are server threads
    silent = [connect() for _ in range(12)]
    time.sleep(3)  # longer than the connection timeout
    context = ssl.create_default_context()
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    raw = socket.create_connection(("127.0.0.1", port), timeout=5)
    with context.wrap_socket(raw, server_hostname="localhost") as client:
        client.sendall(request("tls"))
        assert b"completed" in read_all(client)
    # The silent connections have been closed
    for client in silent:
        client.settimeout(5)
        assert client.recv(1) == b""
