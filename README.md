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
| Signaling server + React frontend | A WebSocket relay and a page that sends a sample resource request. Not yet connected to the C++ streamer. |
| Audio, authentication, peer discovery, NAT traversal | Not started. |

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

The host sends to the client, so the host needs the client's IP and the client's UDP port must be reachable (same network or a forwarded port; there's no NAT traversal yet).

Quick check on one machine:

```bash
scripts/loopback_test.sh      # streams 120 frames over 127.0.0.1, expects 90 decoded
scripts/x11_capture_test.sh   # starts Xvfb with xclock/xeyes/xlogo, streams it, saves the last frame
USE_DISPLAY=:0 scripts/x11_capture_test.sh   # same, with your own desktop
```

A frame the client received from the X11 test (virtual 1920×1080 display, scaled to 1280×720):

![Frame decoded by the client during scripts/x11_capture_test.sh](docs/x11-capture-received.png)

On Slurm, `scripts/slurm/` has a client job (headless; prints its node IP) and a host job (`sbatch --export=ALL,CLIENT_IP=<ip> aether_host.slurm`). Both expect the binary at `build/AetherClient` and are submitted from `scripts/slurm/`. They use the original Delta partition/account; change those for other clusters.

### Signaling server and frontend

```bash
pip install -r requirements.txt
python signaling_server.py          # ws://localhost:6789 (--host/--port to change)

cd aether-frontend && npm install && npm start
```

Open two browser tabs; "Send Resource Request" in one shows up in the other.

## How the stream works

- **Encoder:** FFmpeg/libx264 with `preset=ultrafast`, `tune=zerolatency`, no B-frames and a keyframe every second. SPS/PPS are repeated on keyframes, so a client that joins late starts decoding at the next keyframe.
- **Capture:** `--capture x11` opens FFmpeg's `x11grab` input device on the display, decodes its raw BGR0 frames and converts them to YUV420P at the output size with `swscale`. The default `--capture test` is a moving test pattern.
- **Transport:** each encoded frame is sent as UDP datagrams of at most 1,216 bytes: a 16-byte header (`frame_id`, `chunk_index`, `chunk_count`, `capture_us`) plus up to 1,200 bytes of H.264. This keeps keyframes under the MTU instead of failing with `EMSGSIZE` or relying on IP fragmentation.
- **Client:** reassembles chunks per `frame_id`, drops a frame if a newer one starts before it completed, and hands complete frames to the FFmpeg decoder. It logs how many frames were decoded and dropped.

## Layout

```
main.cpp               host + client (capture, encode, chunked UDP, decode, display)
resource_monitor.*     CPU / memory / disk / GPU (NVML) usage
signaling_server.py    WebSocket relay used by the frontend
aether-frontend/       React app (Create React App)
build_libs.sh          builds FFmpeg/OpenCV into $HOME for clusters without root
scripts/               loopback + X11 capture tests, Slurm jobs
docs/                  README images
```

## Roadmap

- Wayland/PipeWire capture, and the BGRA → YUV420P conversion for the Windows path
- Use the signaling server to exchange host/client addresses instead of passing IPs by hand
- A two-machine run with latency numbers, and packet-loss handling (keyframe requests)
- Audio, authentication and a trust model for sharing resources

## Credits

Aether started as a team project by [Rishabh Ranganathan](https://github.com/RishabhRanganathan) and [Sahith Bodla](https://github.com/bodlasahith). Rishabh wrote the original streamer, resource monitor and signaling server; Sahith built the React frontend, the Delta (NCSA) Slurm setup and the working C++ host. The commit history from the original private repository is preserved here.

## License

MIT, see [LICENSE](LICENSE).
