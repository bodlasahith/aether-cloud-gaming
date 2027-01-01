#!/usr/bin/env python3
"""Start an Aether stream through the signaling server, without typing IP addresses.

Both machines name the same room. The client starts AetherClient listening on
UDP and registers its address; the host waits until a client is in the room,
then starts AetherClient --host pointed at it.

    # anywhere both machines can reach (often the client or host machine itself)
    python signaling_server.py --host 0.0.0.0

    # machine B (client)
    python scripts/aether_connect.py client --signal ws://<server>:6789 --room demo -- --headless

    # machine A (host)
    python scripts/aether_connect.py host --signal ws://<server>:6789 --room demo -- --capture x11

Arguments after `--` go to AetherClient unchanged (--frames, --size, --fps,
--capture, --headless, --snapshot ...). Don't pass --host/--client/--port there:
this script sets them.

The address the host streams to is the one the signaling server saw the client
connect from. If that's wrong (server on the client machine sees 127.0.0.1,
VPNs, proxies), give the client --advertise-ip <its LAN IP>. No NAT traversal:
the host must be able to reach the client's UDP port directly.
"""
import argparse
import asyncio
import json
import os
import subprocess
import sys

import websockets

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_BIN = os.path.join(HERE, "..", "build", "AetherClient")


def connect(url):
    # websockets >= 15 routes through HTTP(S)_PROXY by default; signaling is
    # meant for a LAN/VPN address, so connect directly.
    try:
        return websockets.connect(url, proxy=None)
    except TypeError:  # older websockets: no proxy support, already direct
        return websockets.connect(url)


def log(msg):
    print(f"[aether_connect] {msg}", flush=True)


async def recv_json(ws):
    while True:
        msg = json.loads(await ws.recv())
        if isinstance(msg, dict) and msg.get("type") in ("joined", "peer", "peer_left", "error"):
            return msg
        # anything else is broadcast chatter from other peers (frontend); ignore it


async def wait_process(proc):
    return await asyncio.get_running_loop().run_in_executor(None, proc.wait)


async def run_host(args, extra):
    async with connect(args.signal) as ws:
        join = {"type": "join", "room": args.room, "role": "host"}
        if args.advertise_ip:
            join["ip"] = args.advertise_ip
        await ws.send(json.dumps(join))
        msg = await recv_json(ws)
        if msg["type"] == "error":
            log(f"signaling error: {msg['error']}")
            return 2
        log(f"joined room {args.room!r} as host; waiting for a client...")
        try:
            while True:
                msg = await asyncio.wait_for(recv_json(ws), timeout=args.wait)
                if msg["type"] == "peer" and msg.get("role") == "client":
                    break
                if msg["type"] == "error":
                    log(f"signaling error: {msg['error']}")
                    return 2
        except asyncio.TimeoutError:
            log(f"no client joined within {args.wait:.0f} s")
            return 3
        ip, port = msg["ip"], msg["udp_port"]
        log(f"client is {ip}:{port}; starting stream")
        cmd = [args.bin, "--host", ip, "--port", str(port), *extra]
        log(" ".join(cmd))
        proc = subprocess.Popen(cmd)
        try:
            return await wait_process(proc)
        finally:
            if proc.poll() is None:
                proc.terminate()


async def run_client(args, extra):
    cmd = [args.bin, "--client", "--port", str(args.udp_port), *extra]
    log(" ".join(cmd))
    proc = subprocess.Popen(cmd)
    try:
        await asyncio.sleep(0.3)  # let it bind the UDP port before the host is told about it
        if proc.poll() is not None:
            log(f"AetherClient exited early with {proc.returncode}")
            return proc.returncode or 1
        async with connect(args.signal) as ws:
            join = {"type": "join", "room": args.room, "role": "client", "udp_port": args.udp_port}
            if args.advertise_ip:
                join["ip"] = args.advertise_ip
            await ws.send(json.dumps(join))
            msg = await recv_json(ws)
            if msg["type"] == "error":
                log(f"signaling error: {msg['error']}")
                return 2
            log(f"joined room {args.room!r} as client, advertised {msg['ip']}:{args.udp_port}")

            async def watch_signal():
                while True:
                    m = await recv_json(ws)
                    if m["type"] == "peer":
                        log(f"host {m['ip']} joined; stream should start now")
                    elif m["type"] == "peer_left":
                        log("host left the room")

            watcher = asyncio.ensure_future(watch_signal())
            try:
                return await wait_process(proc)
            finally:
                watcher.cancel()
    except (OSError, websockets.WebSocketException) as e:
        log(f"signaling failed: {e}")
        return 2
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait()


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    extra = []
    if "--" in argv:
        i = argv.index("--")
        argv, extra = argv[:i], argv[i + 1:]
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0],
                                formatter_class=argparse.RawDescriptionHelpFormatter, epilog=__doc__)
    p.add_argument("role", choices=["host", "client"])
    p.add_argument("--signal", default="ws://localhost:6789", help="signaling server URL")
    p.add_argument("--room", required=True, help="room name; both sides must use the same one")
    p.add_argument("--udp-port", type=int, default=5000, help="client: UDP port to receive on")
    p.add_argument("--advertise-ip", help="IPv4 to give the other side instead of what the server sees")
    p.add_argument("--wait", type=float, default=600, help="host: seconds to wait for a client")
    p.add_argument("--bin", default=os.environ.get("AETHER_BIN", DEFAULT_BIN), help="AetherClient binary")
    args = p.parse_args(argv)
    for flag in ("--host", "--client", "--port"):
        if flag in extra:
            p.error(f"{flag} is set by this script; don't pass it after --")
    if not os.path.exists(args.bin):
        p.error(f"AetherClient not found at {args.bin} (build it, or pass --bin / AETHER_BIN)")
    runner = run_host if args.role == "host" else run_client
    try:
        return asyncio.run(runner(args, extra))
    except (OSError, websockets.WebSocketException) as e:
        log(f"signaling failed: {e}")
        return 2
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    sys.exit(main())
