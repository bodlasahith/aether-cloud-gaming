# 📦 Aether — P2P Cloud Gaming Framework

Aether is a peer-to-peer GPU/CPU/memory resource sharing system designed to enable low-latency cloud gaming by allowing users to "borrow" computational resources from each other. Inspired by systems like NVIDIA GeForce Now, Aether allows seamless frame capture, encoding, and streaming between peers.

## ⚙️ Setup Instructions

### 1. Clone the repository

```bash
git clone https://github.com/yourusername/aether.git
cd aether
```

### 2. Install Python 3.11+ with Pyenv (Recommended)

We recommend using [`pyenv`](https://github.com/pyenv/pyenv) to manage your Python versions, especially if you want to upgrade Python only in your home directory:

#### 💡 Pyenv Installation on Linux/macOS:

```bash
rm -rf /u/USER/.pyenv
curl https://pyenv.run | bash
```

Then add the following lines to your shell config (e.g. `~/.bashrc` or `~/.zshrc`):

```bash
export PATH="$HOME/.pyenv/bin:$PATH"
eval "$(pyenv init --path)"
eval "$(pyenv virtualenv-init -)"
```

Restart your shell and install Python:

```bash
pyenv install 3.9.7
pyenv global 3.9.7
```

#### 📦 Windows Users

Use `pyenv-win`: https://github.com/pyenv-win/pyenv-win

## 🧱 Building the C++ Backend

Make sure you have CMake, a C++ compiler (MSVC or GCC), and NVML (bundled with NVIDIA drivers).

```bash
mkdir build
cd build
cmake ..
cmake --build . --config Release
```

## 🛰️ Running the Signaling Server

```bash
python signaling_server.py
```

This will start a WebSocket server on `ws://localhost:8765`.

## 🕹️ Running the Client

After building, run the executable:

```bash
./AetherClient.exe --peer-ip <IP_ADDRESS> --mode <send/receive>
```

## 📸 Features

- Windows Desktop Duplication API for efficient frame capture.
- NVML-based GPU monitoring.
- UDP-based low-latency frame streaming.
- WebSocket signaling server for peer connection setup.
- Modular structure for future extensions (memory sharing, CPU stats, etc.).

## ✅ Requirements

- Python 3.9+
- CMake 3.18+
- NVIDIA GPU + drivers
- Windows 10/11 (Desktop Duplication API support)
- NVML (included in NVIDIA driver)

## 📚 TODO

- Add audio streaming.
- Integrate real-time CPU & memory sharing.
- Build authentication and trust system for P2P sharing.
- Create a React-based frontend dashboard.