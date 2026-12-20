"""Run against the cancellation fixture with one slow worker."""
from pathlib import Path
import socket
import struct
import sys
import time

port = int(sys.argv[1])
enabled = sys.argv[2] == "on"
log = Path("cancellation.out")
offset = log.stat().st_size


def send(name, seconds=0):
    client = socket.create_connection(("127.0.0.1", port), timeout=8)
    client.sendall(
        f"GET /cancel/busy?seconds={seconds}&marker={name} HTTP/1.1\r\n"
        "Host: localhost\r\nConnection: close\r\n\r\n".encode()
    )
    return client


def completed(client):
    with client:
        with client.makefile("rb") as stream:
            reply = stream.read()
    assert b" 200 " in reply and b"completed" in reply, reply


def markers():
    return log.read_bytes()[offset:]


if not enabled:
    # A client may legitimately finish sending before reading the reply.
    half = send("half")
    half.shutdown(socket.SHUT_WR)
    completed(half)
else:
    blocker = send("blocker", 2)
    for _ in range(100):
        if b"entered blocker" in markers():
            break
        time.sleep(0.01)
    else:
        raise AssertionError("slow worker did not start")

    with send("abandoned"):
        pass
    with send("reset") as reset:
        reset.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    live = send("live")
    completed(blocker)
    completed(live)
    observed = markers()
    assert b"entered live" in observed
    assert b"entered abandoned" not in observed and b"entered reset" not in observed, observed
