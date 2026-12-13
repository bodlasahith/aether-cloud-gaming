"""Aether signaling server: relays JSON messages between connected peers.

Every message a peer sends is broadcast to all other connected peers. The
React frontend (aether-frontend) uses this to exchange resource requests.

    pip install -r requirements.txt
    python signaling_server.py                # ws://localhost:6789
    python signaling_server.py --host 0.0.0.0 --port 6789
"""
import argparse
import asyncio
import json

import websockets

connected_peers = set()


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
            print("Received message:", data)
            others = [p for p in connected_peers if p is not websocket]
            # Send concurrently; one slow or closed peer shouldn't block the rest.
            await asyncio.gather(*(p.send(message) for p in others), return_exceptions=True)
    except websockets.ConnectionClosed:
        pass
    finally:
        connected_peers.discard(websocket)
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
