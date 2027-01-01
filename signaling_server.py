"""Aether signaling server: pairs a streaming host with a client, and relays JSON.

Two kinds of messages:

1. Rooms (used by scripts/aether_connect.py to start a stream without typing IPs).
   A peer sends

       {"type": "join", "room": "demo", "role": "client", "udp_port": 5000}
       {"type": "join", "room": "demo", "role": "host"}

   and gets {"type": "joined", ...} back. A room holds one host and one client.
   Once both are in, the server sends each side the other's address:

       to the host:   {"type": "peer", "role": "client", "ip": "...", "udp_port": 5000}
       to the client: {"type": "peer", "role": "host", "ip": "..."}

   "ip" is the address the server saw the peer's WebSocket connection come from,
   unless the peer sent its own "ip" in the join (useful when the server sees a
   proxy, a VPN or 127.0.0.1). There is no NAT traversal: the host must be able
   to reach the client's ip:udp_port directly (same LAN, VPN, or a forwarded port).
   When one side disconnects the other gets {"type": "peer_left", "role": ...}.
   Errors come back as {"type": "error", "error": "..."}.

2. Anything else is broadcast to every other connected peer (the React frontend
   in aether-frontend uses this to exchange resource requests).

    pip install -r requirements.txt
    python signaling_server.py                # ws://localhost:6789
    python signaling_server.py --host 0.0.0.0 --port 6789
"""
import argparse
import asyncio
import ipaddress
import json

import websockets

ROLES = ("host", "client")

connected_peers = set()
# room name -> {"host": member, "client": member}; member = {"ws", "ip", "udp_port"}
rooms = {}
# websocket -> (room, role)
membership = {}


def _remote_ip(websocket):
    addr = getattr(websocket, "remote_address", None)
    ip = addr[0] if addr else None
    # IPv4-mapped IPv6 (::ffff:10.0.0.2) -> 10.0.0.2, which AetherClient --host accepts
    if ip and ip.startswith("::ffff:"):
        ip = ip[len("::ffff:"):]
    return ip


async def _send(websocket, obj):
    try:
        await websocket.send(json.dumps(obj))
    except websockets.ConnectionClosed:
        pass


async def _join(websocket, data):
    room = data.get("room")
    role = data.get("role")
    if not isinstance(room, str) or not room or len(room) > 64:
        return await _send(websocket, {"type": "error", "error": "join needs a room name (1-64 chars)"})
    if role not in ROLES:
        return await _send(websocket, {"type": "error", "error": "role must be 'host' or 'client'"})

    ip = data.get("ip") or _remote_ip(websocket)
    try:
        ipaddress.IPv4Address(ip)
    except (ipaddress.AddressValueError, ValueError):
        return await _send(websocket, {
            "type": "error",
            "error": f"need an IPv4 address for the stream, got {ip!r}; pass one with \"ip\""})

    member = {"ws": websocket, "ip": ip}
    if role == "client":
        port = data.get("udp_port", 5000)
        if not isinstance(port, int) or not 1 <= port <= 65535:
            return await _send(websocket, {"type": "error", "error": "udp_port must be 1-65535"})
        member["udp_port"] = port

    members = rooms.setdefault(room, {})
    current = members.get(role)
    if current is not None and current["ws"] is not websocket:
        return await _send(websocket, {"type": "error", "error": f"room {room!r} already has a {role}"})
    left = _leave_all(websocket)  # a peer is in at most one room
    if left and left[2] and left[0] != room:
        await _send(left[2]["ws"], {"type": "peer_left", "room": left[0], "role": left[1]})
    members = rooms.setdefault(room, {})
    members[role] = member
    membership[websocket] = (room, role)
    print(f"[{room}] {role} joined from {ip}")
    await _send(websocket, {"type": "joined", "room": room, "role": role, "ip": ip})

    host, client = members.get("host"), members.get("client")
    if host and client:
        print(f"[{room}] paired: host {host['ip']} -> client {client['ip']}:{client['udp_port']}")
        await asyncio.gather(
            _send(host["ws"], {"type": "peer", "role": "client", "room": room,
                               "ip": client["ip"], "udp_port": client["udp_port"]}),
            _send(client["ws"], {"type": "peer", "role": "host", "room": room, "ip": host["ip"]}),
        )


def _leave_all(websocket):
    """Remove the peer from its room; return (room, role, other member) or None."""
    where = membership.pop(websocket, None)
    if not where:
        return None
    room, role = where
    members = rooms.get(room, {})
    if members.get(role, {}).get("ws") is websocket:
        del members[role]
    other = members.get("client" if role == "host" else "host")
    if not members:
        rooms.pop(room, None)
    return room, role, other


async def handler(websocket, path=None):
    # `path` is accepted for websockets < 10.1, which passed it; newer
    # versions call handler(websocket) only.
    print("New peer connected.")
    connected_peers.add(websocket)
    try:
        async for message in websocket:
            try:
                data = json.loads(message)
            except json.JSONDecodeError:
                print("Ignoring non-JSON message")
                continue
            if isinstance(data, dict) and data.get("type") == "join":
                await _join(websocket, data)
                continue
            print("Received message:", data)
            others = [p for p in connected_peers if p is not websocket]
            # Send concurrently; one slow or closed peer shouldn't block the rest.
            await asyncio.gather(*(p.send(message) for p in others), return_exceptions=True)
    except websockets.ConnectionClosed:
        pass
    finally:
        connected_peers.discard(websocket)
        left = _leave_all(websocket)
        if left:
            room, role, other = left
            print(f"[{room}] {role} left")
            if other:
                await _send(other["ws"], {"type": "peer_left", "room": room, "role": role})
        print("Peer disconnected. Current peers:", len(connected_peers))


async def main(host, port):
    async with websockets.serve(handler, host, port):
        print(f"Signaling server started at ws://{host}:{port}")
        await asyncio.Future()  # run forever


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--host", default="localhost")
    parser.add_argument("--port", type=int, default=6789)
    args = parser.parse_args()
    asyncio.run(main(args.host, args.port))
