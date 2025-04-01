# signaling_server.py
import asyncio
import websockets
import json

# Keep track of connected peers
connected_peers = set()

async def handler(websocket, path):
    print("New peer connected.")
    connected_peers.add(websocket)
    try:
        async for message in websocket:
            data = json.loads(message)
            print("Received message:", data)
            # Broadcast message to all other connected peers
            for peer in connected_peers:
                if peer != websocket:
                    await peer.send(message)
    except websockets.ConnectionClosed:
        print("Peer disconnected.")
    finally:
        connected_peers.remove(websocket)
        print("Current peers:", len(connected_peers))

async def main():
    async with websockets.serve(handler, "localhost", 6789):
        print("Signaling server started at ws://localhost:6789")
        await asyncio.Future()  # Run forever

if __name__ == "__main__":
    asyncio.run(main())
