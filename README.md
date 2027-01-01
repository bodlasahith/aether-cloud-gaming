# Aether: P2P Cloud Gaming Framework

Aether is an experiment in peer-to-peer cloud gaming: one machine (the **host**) captures and encodes frames as H.264 and streams them over UDP to another machine (the **client**), which decodes and displays them. The longer-term idea is letting users "borrow" GPU/CPU/memory from each other, the way GeForce Now rents out datacenter GPUs.

## Status

| Piece | State |
| --- | --- |
| H.264 encode → UDP → decode (Linux) | **Works.** Tested host → client over loopback at 1280×720/30 fps. Frames are split into MTU-sized chunks and reassembled. |
| Screen capture (Linux, X11) | **Works** via FFmpeg's `x11grab` (`--capture x11`). Tested on a virtual display (Xvfb): 150/150 frames of a 1920×1080 screen scaled to 1280×720 decoded over loopback. Wayland/PipeWire not supported yet. |
| Screen capture (Windows, Desktop Duplication API) | Code exists in `main.cpp` but is **untested**. It outputs BGRA, which still needs converting to YUV420P before encoding, and the client side is POSIX-only. |
| Latency measurement | **Works.** Every frame carries its capture time; the client reports capture-to-decode latency (median / p95 / max). Loopback in the cloud: ~2 ms median at 720p30. Across two machines the number is only as good as their clock sync (NTP/chrony). |
| Client display | OpenCV window if OpenCV is found at build time; otherwise headless (decode + log). |
| Resource monitor | CPU, memory and disk on Linux/Windows; GPU via NVML when available. Printed by the host once a second. |
| Packet loss | **Handled.** Missing chunks are first re-requested (NACK): the host keeps the last ~1 s of encoded frames and resends just those chunks, and the client holds later frames until the gap is filled. Only if that fails does the client freeze on the last good picture and ask for a keyframe. Loopback, 300 frames, simulated loss and round trip: at 5% loss / 40 ms RTT, **1 freeze and 298/300 frames shown** vs 30 freezes and 160/300 with keyframe requests alone (and 207 visibly corrupted frames with no recovery at all). The cost is delay: while a chunk is being repaired the frames behind it wait, so capture-to-decode p95 goes from ~43 to ~116 ms in that run. Not yet measured on a real network. |
| Signaling (pairing host and client) | **Works.** Both sides join a named room on the WebSocket signaling server; `scripts/aether_connect.py` then starts the stream with the address the server saw, so nobody types an IP. Tested on one machine (loopback and the machine's own LAN address). |
| React frontend | A page that sends a sample resource request through the signaling server's broadcast. Not connected to the streamer. |
| Audio, authentication, NAT traversal | Not started. |

## Build (Linux)

Needs CMake ≥ 3.16, a C++17 compiler, pkg-config and FFmpeg development libraries with an H.264 encoder (libx264). OpenCV and NVML are optional.

```bash
# Ubuntu/Debian
sudo apt install cmake g++ pkg-config libavcodec-dev libavformat-dev libavutil-dev libswscale-dev
sudo apt install libavdevice-dev      # optional: X11 screen capture on the host
sudo apt install libopencv-dev        # optional: client video window

cmake -S . -B build
cmake --build build -j
```

CMake prints whether it found libavdevice, OpenCV and NVML. Disable them with `-DAETHER_WITH_X11GRAB=OFF` / `-DAETHER_WITH_OPENCV=OFF` / `-DAETHER_WITH_NVML=OFF`.

On a cluster without root (e.g. NCSA Delta), `build_libs.sh` builds NASM, FFmpeg and OpenCV into `$HOME`, and CMake looks there automatically.

## Run

```bash
# Machine B (client): listen on UDP 5000
./build/AetherClient --client               # add --headless for no window

# Machine A (host): stream to machine B
./build/AetherClient --host <client_ip>     # --port 5000 --size 1280x720 --fps 30 --frames N

# ...or stream the host's actual screen (X11; Wayland sessions need XWayland)
./build/AetherClient --host <client_ip> --capture x11          # --display :0 (default: $DISPLAY)
```

The host captures the whole screen and scales it to `--size`. The client prints capture-to-decode latency every 30 frames and a median / p95 / max summary when it exits (`--frames N` makes it exit; `--snapshot out.ppm` saves the last frame it decoded).

After a loss the client asks for the missing chunks, and if they don't arrive in time it freezes and requests a keyframe (see "How the stream works"). Client `--no-nack` skips the resend step (keyframe requests only), host `--no-retransmit` ignores resend requests (to exercise the fallback), and `--no-recovery` on both sides turns all of it off, for comparison. `--loss PCT` on the client drops that share of received datagrams at random (`--loss-seed N`), and `--rtt MS` holds every received datagram MS ms to simulate a round trip, so you can try it without a bad network; `--nack-wait MS` is the minimum time a frame is held for repair (default 60); `--idle-timeout S` makes the client exit and print its summary once the stream has been silent for S seconds.

The host sends to the client, so the host needs the client's IP and the client's UDP port must be reachable (same network or a forwarded port; there's no NAT traversal yet).

### Connect by room name (no IPs)

Run the signaling server somewhere both machines can reach (either machine is fine), then give both sides the same room name:

```bash
pip install -r requirements.txt
python signaling_server.py --host 0.0.0.0                       # machine A, B or a third one

# Machine B (client)
python scripts/aether_connect.py client --signal ws://<server>:6789 --room demo -- --headless

# Machine A (host)
python scripts/aether_connect.py host --signal ws://<server>:6789 --room demo -- --capture x11
```

Either side can start first. The client starts `AetherClient --client` and registers its UDP port; when the host joins, the server tells it the client's address and the host starts `AetherClient --host <that address>`. Arguments after `--` go to `AetherClient` (`--frames`, `--size`, `--fps`, `--capture`, `--snapshot`, ...). The address is the one the server saw the client connect from; if that's wrong (server on the client machine sees `127.0.0.1`, VPNs), pass `--advertise-ip <client's LAN IP>` to the client. The protocol (`join` / `joined` / `peer` / `peer_left`) is documented at the top of `signaling_server.py`.

Quick check on one machine:

```bash
scripts/loopback_test.sh      # streams 120 frames over 127.0.0.1, expects 90 decoded
scripts/signaling_test.sh     # same, but paired through the signaling server by room name
scripts/loss_test.sh          # simulated loss in 4 modes (NACK, keyframe-only, fallback, none) + late join (LOSS=5 RTT=40 to change)
python scripts/test_signaling.py   # signaling protocol checks (no AetherClient needed)
scripts/x11_capture_test.sh   # starts Xvfb with xclock/xeyes/xlogo, streams it, saves the last frame
USE_DISPLAY=:0 scripts/x11_capture_test.sh   # same, with your own desktop
```

A frame the client received from the X11 test (virtual 1920×1080 display, scaled to 1280×720):

![Frame decoded by the client during scripts/x11_capture_test.sh](docs/x11-capture-received.png)

On Slurm, `scripts/slurm/` has a client job (headless; prints its node IP) and a host job (`sbatch --export=ALL,CLIENT_IP=<ip> aether_host.slurm`). Both expect the binary at `build/AetherClient` and are submitted from `scripts/slurm/`. They use the original Delta partition/account; change those for other clusters.

### Frontend

```bash
pip install -r requirements.txt
python signaling_server.py          # ws://localhost:6789 (--host/--port to change)

cd aether-frontend && npm install && npm start
```

Open two browser tabs; "Send Resource Request" in one shows up in the other. Messages that aren't room `join`s are still broadcast to every connected peer, as before.

## How the stream works

- **Encoder:** FFmpeg/libx264 with `preset=ultrafast`, `tune=zerolatency`, no B-frames and a keyframe every second. SPS/PPS are repeated on keyframes, so a client that joins late starts decoding at the next keyframe.
- **Capture:** `--capture x11` opens FFmpeg's `x11grab` input device on the display, decodes its raw BGR0 frames and converts them to YUV420P at the output size with `swscale`. The default `--capture test` is a moving test pattern.
- **Transport:** each encoded frame is sent as UDP datagrams of at most 1,216 bytes: a 16-byte header (`frame_id`, `chunk_index`, `chunk_count`, `capture_us`) plus up to 1,200 bytes of H.264. This keeps keyframes under the MTU instead of failing with `EMSGSIZE` or relying on IP fragmentation.
- **Client:** reassembles chunks per `frame_id`, drops a frame if a newer one starts before it completed, and hands complete frames to the FFmpeg decoder. It logs how many frames were decoded and dropped.
- **Loss recovery:** every P-frame references the one before it, so one lost frame corrupts every frame until the next keyframe (up to a second at the default GOP). When a frame is incomplete or a `frame_id` is skipped, the client stops feeding the decoder until a frame with an IDR slice arrives, and sends an 8-byte `AKFR` + last `frame_id` datagram back to the address the video came from, repeating every 100 ms while it waits. The host answers requests as they arrive while it waits for the next frame, accepts requests only from the client's IP, and marks the next frame `AV_PICTURE_TYPE_I` (x264 `forced-idr`), at most once every 3 frames. The client's exit summary reports losses, time to a clean picture (median / p95 / max), frames skipped while frozen and requests sent; the host reports requests received and keyframes forced. Requests go back to the host's sending port, which ordinary stateful firewalls allow as a reply; across NAT this needs the same traversal work as the stream itself.

- **Retransmission (NACK):** a keyframe is a big hammer for one lost 1,200-byte chunk (a freeze of at least a round trip plus a frame, and a bitrate spike), so the client tries a resend first. It delivers frames to the decoder strictly in `frame_id` order and keeps up to 64 in a reorder buffer. When a chunk index is skipped inside a frame, or a newer frame arrives while an older one is incomplete, it sends `ANAK` + `frame_id` + the missing chunk indices (or `0xFFFF` = the whole frame, when a `frame_id` never showed up at all). The host keeps its last 32 encoded frames and resends those chunks unchanged, immediately. The client measures the round trip from these resends and repeats a NACK only once its answer is overdue (1.25 × RTT, at least 20 ms, at most 3 tries). A frame that is still incomplete after the hold time (`--nack-wait`, default 60 ms, raised to 2.5 × RTT so a lost resend can be retried, capped at 250 ms) is given up and the keyframe path above takes over. Trade-off: frames behind a gap wait for it, so repaired stretches add about one round trip of delay instead of a freeze. Old clients never send NACKs; a new client talking to an old host just falls back to keyframes after the hold.

  | 300 frames, loopback | 2% loss, 0 ms RTT | 5% loss, 40 ms RTT | 10% loss, 40 ms RTT |
  | --- | --- | --- | --- |
  | NACK + keyframe fallback (default) | 0 freezes, 300/300 shown | 1 freeze, 298/300 | 0 freezes, 300/300 |
  | keyframe requests only (`--no-nack`) | 19 freezes, 241/300 | 30 freezes, 160/300 | 28 freezes, 82/300 |
  | no recovery | 176 corrupted frames | 207 corrupted | 177 corrupted |
  | capture-to-decode p95, NACK vs keyframe-only | 3.2 vs 3.0 ms | 116 vs 43 ms | 143 vs 43 ms |

  From `scripts/loss_test.sh` (seed 7; RTT is simulated by delaying received datagrams, so latency includes the whole simulated round trip). Simulated loss is independent per datagram; real Wi-Fi loss comes in bursts, which this hasn't been tested against.

## Layout

```
main.cpp               host + client (capture, encode, chunked UDP, decode, display)
resource_monitor.*     CPU / memory / disk / GPU (NVML) usage
signaling_server.py    WebSocket signaling: host/client rooms + broadcast relay for the frontend
aether-frontend/       React app (Create React App)
build_libs.sh          builds FFmpeg/OpenCV into $HOME for clusters without root
scripts/               aether_connect.py (pair by room), loopback / signaling / X11 tests, Slurm jobs
docs/                  README images
```

## Roadmap

- Wayland/PipeWire capture, and the BGRA → YUV420P conversion for the Windows path
- A two-machine run with latency and real-network loss numbers
- Smarter loss handling: NACK is done; next is forward error correction for high-RTT links where a resend arrives too late, and adapting bitrate to the measured loss
- Audio, authentication and a trust model for sharing resources

## Credits

Aether started as a team project by [Rishabh Ranganathan](https://github.com/RishabhRanganathan) and [Sahith Bodla](https://github.com/bodlasahith). Rishabh wrote the original streamer, resource monitor and signaling server; Sahith built the React frontend, the Delta (NCSA) Slurm setup and the working C++ host. The commit history from the original private repository is preserved here.

## License

MIT, see [LICENSE](LICENSE).
