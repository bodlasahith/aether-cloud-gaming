#!/usr/bin/env python3
"""Protocol tests for signaling_server.py rooms (no AetherClient needed).

    pip install -r requirements.txt
    python scripts/test_signaling.py
"""
import asyncio
import json
import os
import socket
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))

import websockets  # noqa: E402

import signaling_server  # noqa: E402


async def recv(ws, timeout=2):
    return json.loads(await asyncio.wait_for(ws.recv(), timeout))


async def join(url, **fields):
    ws = await websockets.connect(url)
    await ws.send(json.dumps({"type": "join", **fields}))
    return ws, await recv(ws)


async def no_message(ws, timeout=0.3):
    try:
        await asyncio.wait_for(ws.recv(), timeout)
    except asyncio.TimeoutError:
        return True
    return False


async def main():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    url = f"ws://127.0.0.1:{port}"
    checks = []

    def check(name, ok):
        checks.append((name, bool(ok)))
        print(("PASS " if ok else "FAIL ") + name)

    async with websockets.serve(signaling_server.handler, "127.0.0.1", port):
        # client first, host second: both get the other's address
        c, j = await join(url, room="demo", role="client", udp_port=5055)
        check("client joined, server reports its address", j == {"type": "joined", "room": "demo", "role": "client", "ip": "127.0.0.1"})
        h, j = await join(url, room="demo", role="host")
        check("host joined", j["type"] == "joined" and j["role"] == "host")
        check("host told client's ip + udp port", await recv(h) == {"type": "peer", "role": "client", "room": "demo", "ip": "127.0.0.1", "udp_port": 5055})
        check("client told host's ip", await recv(c) == {"type": "peer", "role": "host", "room": "demo", "ip": "127.0.0.1"})

        # a second client in the same room is refused
        c2, j = await join(url, room="demo", role="client")
        check("second client in a room refused", j["type"] == "error" and "already has a client" in j["error"])
        await c2.close()

        # host leaving notifies the client, and frees the role
        await h.close()
        check("client told host left", await recv(c) == {"type": "peer_left", "room": "demo", "role": "host"})
        h2, j = await join(url, room="demo", role="host")
        check("new host can join the room", j["type"] == "joined")
        check("new host gets the waiting client", (await recv(h2))["udp_port"] == 5055)
        await recv(c)  # client's peer message for the new host
        await h2.close(); await recv(c)
        await c.close()
        await asyncio.sleep(0.1)
        check("empty rooms are cleaned up", "demo" not in signaling_server.rooms and not signaling_server.membership)

        # host first, client with an advertised ip
        h, _ = await join(url, room="r2", role="host")
        c, j = await join(url, room="r2", role="client", udp_port=6000, ip="192.168.1.20")
        check("advertised ip used instead of the connection address", j["ip"] == "192.168.1.20")
        check("host gets the advertised ip", (await recv(h))["ip"] == "192.168.1.20")
        await recv(c)

        # rooms are separate
        other, _ = await join(url, room="r3", role="host")
        check("other rooms don't hear about r2", await no_message(other))

        # bad input
        bad, j = await join(url, room="", role="host")
        check("empty room rejected", j["type"] == "error")
        await bad.close()
        bad, j = await join(url, room="x", role="viewer")
        check("bad role rejected", j["type"] == "error")
        await bad.close()
        bad, j = await join(url, room="x", role="client", udp_port=70000)
        check("bad udp port rejected", j["type"] == "error")
        await bad.close()
        bad, j = await join(url, room="x", role="client", ip="not-an-ip")
        check("bad advertised ip rejected", j["type"] == "error")
        await bad.close()

        # non-join messages are still broadcast (frontend behaviour)
        a = await websockets.connect(url)
        b = await websockets.connect(url)
        await a.send(json.dumps({"type": "resource_request", "from": "peer1"}))
        check("other messages still broadcast", (await recv(b))["type"] == "resource_request")
        for ws in (a, b, h, c, other):
            await ws.close()

    failed = [n for n, ok in checks if not ok]
    print(f"{len(checks) - len(failed)}/{len(checks)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
