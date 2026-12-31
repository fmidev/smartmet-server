"""Connections which time out: queued requests (queued) and unfinished TLS handshakes (tls).

Also requests arriving in small pieces (pieces) and running out of file descriptors (files),
which need the pid of the server as the third argument.
"""
from pathlib import Path
import os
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


def cpu_time():
    fields = Path("/proc/{}/stat".format(sys.argv[3])).read_text().rsplit(")", 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")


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
elif sys.argv[2] == "pieces":
    # The work must not depend on the number of pieces the request arrives in
    head = (
        b"POST /cancel/none HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n"
        b"Content-Type: application/x-www-form-urlencoded\r\n"
    )
    large = head
    while len(large) < 60000:
        large += b"X-Header-%d: %s\r\n" % (len(large), b"a" * 40)
    chunks = b"1\r\na\r\n" * 10000 + b"0\r\n\r\n"
    for start, body, step in (
        (large + b"Content-Length: 20000\r\n\r\n", b"a" * 20000, 1),
        (head + b"Transfer-Encoding: chunked\r\n\r\n", chunks, 3),
        (head, large[len(head):] + b"\r\n", 3),
    ):
        client = connect()
        client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        used = cpu_time()
        client.sendall(start)
        for i in range(0, len(body), step):
            client.sendall(body[i : i + step])
            time.sleep(0.00005)
        reply = read_all(client)
        used = cpu_time() - used
        print("        {} pieces, {:.2f} s of CPU".format(len(body) // step, used))
        assert b" 404 " in reply.split(b"\r\n")[0], reply
        assert used < 2, used
elif sys.argv[2] == "files":
    # More connections than the server has file descriptors for
    clients = [connect() for _ in range(120)]
    time.sleep(1)
    used = cpu_time()
    time.sleep(2)
    used = cpu_time() - used
    print("        {:.2f} s of CPU in 2 s".format(used))
    assert markers().count(b"Failed to accept a connection") == 1, markers()
    assert used < 0.5, used
    for client in clients:
        client.close()
    time.sleep(1)
    live = connect()
    live.sendall(request("live"))
    assert b"completed" in read_all(live)
else:
    # More silent clients than there are server threads. Many more: their timeouts expire
    # together, and each one ends a handshake which another server thread then handles
    # while the first one is closing the socket. A dozen clients do not show a server
    # crashing there, 200 do almost always.
    silent = [connect() for _ in range(200)]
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
