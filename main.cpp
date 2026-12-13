#include <iostream>
#include <thread>
#include <chrono>
#include <vector>
#include <string>
#include <cstring>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <algorithm>
#include "resource_monitor.h"

// Include FFmpeg headers (ensure C linkage)
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/time.h>
#include <libswscale/swscale.h>
}

// Networking includes based on platform
#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #pragma comment(lib, "ws2_32.lib")
#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <unistd.h>
#endif

// The client only opens a window when built with OpenCV (CMake option
// AETHER_WITH_OPENCV). Without it, or with --headless, it decodes and logs.
#ifdef AETHER_WITH_OPENCV
    #include <opencv2/opencv.hpp>
#endif

// Windows Desktop Duplication API includes
#ifdef _WIN32
    #include <d3d11.h>
    #include <dxgi1_2.h>
    #include <windows.h>
    #pragma comment(lib, "d3d11.lib")
    #pragma comment(lib, "dxgi.lib")
#endif

const int DEFAULT_PORT = 5000;
const int BUFFER_SIZE = 65536; // Max UDP datagram we read

// ---------------------------------------------------------------------------
// Wire format. One encoded H.264 packet (one video frame) is split into chunks
// small enough to fit a typical 1500-byte MTU, so large keyframes don't fail
// with EMSGSIZE or get IP-fragmented. Each datagram is:
//   [frame_id u32][chunk_index u16][chunk_count u16][payload <= CHUNK_PAYLOAD]
// all big-endian. The client reassembles a frame once every chunk arrived and
// drops frames that are incomplete when a newer frame_id shows up.
// ---------------------------------------------------------------------------
const size_t CHUNK_HEADER = 8;
const size_t CHUNK_PAYLOAD = 1200;

static void putU32(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void putU16(uint8_t* p, uint16_t v) { p[0] = v >> 8; p[1] = v; }
static uint32_t getU32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
static uint16_t getU16(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }

struct HostOptions {
    std::string destIp;
    int port = DEFAULT_PORT;
    int width = 1280, height = 720, fps = 30;
    long maxFrames = -1;  // -1 = run forever
};

struct ClientOptions {
    int port = DEFAULT_PORT;
    bool headless = false;
    long maxFrames = -1;  // exit after this many decoded frames
};

// Initialize a UDP socket and destination address.
int initUDPSocket(struct sockaddr_in &destAddr, const std::string& destIp, int port) {
#ifdef _WIN32
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2,2), &wsaData) != 0) {
         std::cerr << "WSAStartup failed" << std::endl;
         return -1;
    }
#endif
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
         std::cerr << "Failed to create socket" << std::endl;
         return -1;
    }
    std::memset(&destAddr, 0, sizeof(destAddr));
    destAddr.sin_family = AF_INET;
    destAddr.sin_port = htons(port);
    if (inet_pton(AF_INET, destIp.c_str(), &destAddr.sin_addr) != 1) {
         std::cerr << "Invalid destination IPv4 address: " << destIp << std::endl;
         return -1;
    }
    return sock;
}

// Initialize an FFmpeg H.264 encoder tuned for low latency.
AVCodecContext* initEncoder(int width, int height, int fps) {
    const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_H264);
    if (!codec) {
         std::cerr << "H264 encoder not found (FFmpeg needs libx264 or another H.264 encoder)" << std::endl;
         return nullptr;
    }
    AVCodecContext *c = avcodec_alloc_context3(codec);
    if (!c) {
         std::cerr << "Could not allocate video codec context" << std::endl;
         return nullptr;
    }
    c->bit_rate = 2000000;
    c->width = width;
    c->height = height;
    c->time_base = AVRational{1, fps};
    c->framerate = AVRational{fps, 1};
    c->gop_size = fps;        // one keyframe per second so a late client can join
    c->max_b_frames = 0;      // B-frames add a frame of latency
    c->pix_fmt = AV_PIX_FMT_YUV420P;
    // x264: no lookahead buffering. Ignored by encoders that don't have these options.
    av_opt_set(c->priv_data, "preset", "ultrafast", 0);
    av_opt_set(c->priv_data, "tune", "zerolatency", 0);
    // Put SPS/PPS in every keyframe so the client can start decoding mid-stream.
    av_opt_set(c->priv_data, "x264-params", "repeat-headers=1", 0);
    if (avcodec_open2(c, codec, NULL) < 0) {
         std::cerr << "Could not open codec" << std::endl;
         avcodec_free_context(&c);
         return nullptr;
    }
    std::cout << "Encoder: " << codec->name << " " << width << "x" << height << " @ " << fps << " fps" << std::endl;
    return c;
}

#ifdef _WIN32
// Windows implementation using the Desktop Duplication API for screen capture.
AVFrame* captureFrame(int width, int height) {
    // Static objects to initialize once.
    static bool initialized = false;
    static ID3D11Device* d3dDevice = nullptr;
    static ID3D11DeviceContext* d3dContext = nullptr;
    static IDXGIOutputDuplication* deskDupl = nullptr;
    static ID3D11Texture2D* stagingTex = nullptr;

    HRESULT hr = S_OK;
    if (!initialized) {
        // Create a D3D11 device.
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            0,
            nullptr,
            0,
            D3D11_SDK_VERSION,
            &d3dDevice,
            nullptr,
            &d3dContext);
        if (FAILED(hr)) {
            std::cerr << "Failed to create D3D11 device." << std::endl;
            return nullptr;
        }

        // Obtain DXGI device.
        IDXGIDevice* dxgiDevice = nullptr;
        hr = d3dDevice->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDevice);
        if (FAILED(hr)) {
            std::cerr << "Failed to get IDXGIDevice." << std::endl;
            return nullptr;
        }

        // Get the adapter.
        IDXGIAdapter* dxgiAdapter = nullptr;
        hr = dxgiDevice->GetParent(__uuidof(IDXGIAdapter), (void**)&dxgiAdapter);
        dxgiDevice->Release();
        if (FAILED(hr)) {
            std::cerr << "Failed to get IDXGIAdapter." << std::endl;
            return nullptr;
        }

        // Get the first output (monitor).
        IDXGIOutput* dxgiOutput = nullptr;
        hr = dxgiAdapter->EnumOutputs(0, &dxgiOutput);
        dxgiAdapter->Release();
        if (FAILED(hr)) {
            std::cerr << "Failed to get IDXGIOutput." << std::endl;
            return nullptr;
        }

        // Query for IDXGIOutput1.
        IDXGIOutput1* dxgiOutput1 = nullptr;
        hr = dxgiOutput->QueryInterface(__uuidof(IDXGIOutput1), (void**)&dxgiOutput1);
        dxgiOutput->Release();
        if (FAILED(hr)) {
            std::cerr << "Failed to get IDXGIOutput1." << std::endl;
            return nullptr;
        }

        // Duplicate the output.
        hr = dxgiOutput1->DuplicateOutput(d3dDevice, &deskDupl);
        dxgiOutput1->Release();
        if (FAILED(hr)) {
            std::cerr << "Failed to duplicate output." << std::endl;
            return nullptr;
        }

        // Create a staging texture for CPU read access.
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; // Desktop Duplication outputs BGRA.
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

        hr = d3dDevice->CreateTexture2D(&desc, nullptr, &stagingTex);
        if (FAILED(hr)) {
            std::cerr << "Failed to create staging texture." << std::endl;
            return nullptr;
        }

        initialized = true;
    }

    // Acquire the next frame.
    IDXGIResource* desktopResource = nullptr;
    DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
    hr = deskDupl->AcquireNextFrame(500, &frameInfo, &desktopResource);
    if (FAILED(hr)) {
         // No new frame or an error occurred.
         return nullptr;
    }

    // Get the captured frame as a texture.
    ID3D11Texture2D* acquiredTex = nullptr;
    hr = desktopResource->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&acquiredTex);
    desktopResource->Release();
    if (FAILED(hr)) {
         deskDupl->ReleaseFrame();
         return nullptr;
    }

    // Copy the captured frame to the staging texture.
    d3dContext->CopyResource(stagingTex, acquiredTex);
    acquiredTex->Release();

    // Map the staging texture to access its pixel data.
    D3D11_MAPPED_SUBRESOURCE mapped;
    hr = d3dContext->Map(stagingTex, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
         deskDupl->ReleaseFrame();
         return nullptr;
    }

    // Create an AVFrame in BGRA format.
    AVFrame* frame = av_frame_alloc();
    if (!frame) {
         d3dContext->Unmap(stagingTex, 0);
         deskDupl->ReleaseFrame();
         return nullptr;
    }
    frame->format = AV_PIX_FMT_BGRA;
    frame->width = width;
    frame->height = height;
    if (av_frame_get_buffer(frame, 32) < 0) {
         std::cerr << "Could not allocate AVFrame buffer." << std::endl;
         d3dContext->Unmap(stagingTex, 0);
         deskDupl->ReleaseFrame();
         av_frame_free(&frame);
         return nullptr;
    }

    // Copy pixel data row-by-row.
    for (int y = 0; y < height; y++) {
         memcpy(frame->data[0] + y * frame->linesize[0],
                (char*)mapped.pData + y * mapped.RowPitch,
                width * 4);
    }

    // Unmap the texture and release the frame.
    d3dContext->Unmap(stagingTex, 0);
    deskDupl->ReleaseFrame();

    return frame;
}
#else
// Linux (or fallback): no screen capture yet. Generates a moving test pattern
// (a bright bar sliding across a gradient) so the stream is visibly alive.
AVFrame* captureFrame(int width, int height) {
    static long frameIndex = 0;
    AVFrame* frame = av_frame_alloc();
    if (!frame) return nullptr;
    frame->format = AV_PIX_FMT_YUV420P;
    frame->width = width;
    frame->height = height;
    if (av_frame_get_buffer(frame, 32) < 0) {
         av_frame_free(&frame);
         return nullptr;
    }
    int barX = (frameIndex * 8) % width;
    for (int y = 0; y < height; y++) {
         uint8_t* row = frame->data[0] + y * frame->linesize[0];
         for (int x = 0; x < width; x++) {
              bool inBar = x >= barX && x < barX + width / 16;
              row[x] = inBar ? 235 : (uint8_t)(16 + (x * 200) / width);
         }
    }
    for (int y = 0; y < height / 2; y++) {
         std::memset(frame->data[1] + y * frame->linesize[1], 96 + (frameIndex % 64), width / 2);
         std::memset(frame->data[2] + y * frame->linesize[2], 160, width / 2);
    }
    frame->pts = frameIndex++;
    return frame;
}
#endif

// Split one encoded packet into chunks and send them. Returns false on a socket error.
bool sendChunked(int sock, const sockaddr_in& destAddr, uint32_t frameId, const uint8_t* data, size_t size) {
    size_t count = (size + CHUNK_PAYLOAD - 1) / CHUNK_PAYLOAD;
    if (count == 0 || count > 0xFFFF) {
        std::cerr << "Encoded frame too large to send (" << size << " bytes)" << std::endl;
        return false;
    }
    uint8_t dgram[CHUNK_HEADER + CHUNK_PAYLOAD];
    for (size_t i = 0; i < count; i++) {
        size_t off = i * CHUNK_PAYLOAD;
        size_t len = std::min(CHUNK_PAYLOAD, size - off);
        putU32(dgram, frameId);
        putU16(dgram + 4, (uint16_t)i);
        putU16(dgram + 6, (uint16_t)count);
        std::memcpy(dgram + CHUNK_HEADER, data + off, len);
        if (sendto(sock, (const char*)dgram, (int)(CHUNK_HEADER + len), 0,
                   (const struct sockaddr*)&destAddr, sizeof(destAddr)) < 0) {
            perror("sendto");
            return false;
        }
    }
    return true;
}

// Encode the captured frame (or flush with frame == nullptr) and send every
// packet the encoder produces. Returns the number of packets sent, or -1.
int encodeAndSendFrame(AVFrame* frame, AVCodecContext* enc_ctx, int sock, const sockaddr_in& destAddr, uint32_t& nextFrameId) {
    if (avcodec_send_frame(enc_ctx, frame) < 0) {
         std::cerr << "Error sending frame for encoding" << std::endl;
         return -1;
    }
    AVPacket* pkt = av_packet_alloc();
    int sent = 0;
    while (true) {
        int ret = avcodec_receive_packet(enc_ctx, pkt);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
        if (ret < 0) {
            std::cerr << "Error during encoding" << std::endl;
            sent = -1;
            break;
        }
        bool ok = sendChunked(sock, destAddr, nextFrameId++, pkt->data, pkt->size);
        av_packet_unref(pkt);
        if (!ok) { sent = -1; break; }
        sent++;
    }
    av_packet_free(&pkt);
    return sent;
}

void runHost(const HostOptions& opt) {
    std::cout << "Aether host: streaming to " << opt.destIp << ":" << opt.port << std::endl;

    AVCodecContext* encoder = initEncoder(opt.width, opt.height, opt.fps);
    if (!encoder) {
        std::cerr << "Failed to initialize encoder" << std::endl;
        return;
    }

    struct sockaddr_in destAddr;
    int sock = initUDPSocket(destAddr, opt.destIp, opt.port);
    if (sock < 0) {
        avcodec_free_context(&encoder);
        std::cerr << "Failed to initialize UDP socket" << std::endl;
        return;
    }

    uint32_t nextFrameId = 0;
    auto frameInterval = std::chrono::microseconds(1000000 / opt.fps);
    auto nextTick = std::chrono::steady_clock::now();
    for (long n = 0; opt.maxFrames < 0 || n < opt.maxFrames; n++) {
        if (n % opt.fps == 0) {
            ResourceStatus status = getResourceStatus();
            std::cout << "Resource Status - CPU: " << status.cpuUsage << "%, "
                      << "Memory: " << status.memoryUsage << "%, "
                      << "GPU: " << status.gpuUsage << "%, "
                      << "Storage: " << status.storageUsage << "%" << std::endl;
        }

        AVFrame* frame = captureFrame(opt.width, opt.height);
        if (!frame) {
            std::cerr << "Failed to capture frame" << std::endl;
            break;
        }
        // NOTE: the Windows capture path produces BGRA; it still needs an
        // sws_scale conversion to YUV420P before this encoder will accept it.
        encodeAndSendFrame(frame, encoder, sock, destAddr, nextFrameId);
        av_frame_free(&frame);

        nextTick += frameInterval;
        std::this_thread::sleep_until(nextTick);
    }
    encodeAndSendFrame(nullptr, encoder, sock, destAddr, nextFrameId);  // flush
    std::cout << "Host done: sent " << nextFrameId << " encoded frames." << std::endl;

    avcodec_free_context(&encoder);
#ifdef _WIN32
    closesocket(sock);
    WSACleanup();
#else
    close(sock);
#endif
}

#ifndef _WIN32
void runClient(const ClientOptions& opt) {
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec) {
        std::cerr << "H.264 decoder not found!" << std::endl;
        return;
    }
    AVCodecContext* codecCtx = avcodec_alloc_context3(codec);
    if (!codecCtx || avcodec_open2(codecCtx, codec, nullptr) < 0) {
        std::cerr << "Could not open H.264 decoder!" << std::endl;
        return;
    }

    bool display = !opt.headless;
#ifndef AETHER_WITH_OPENCV
    if (display) {
        std::cout << "Built without OpenCV: running headless (decode + log only)." << std::endl;
        display = false;
    }
#endif

    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    AVFrame* rgbFrame = av_frame_alloc();
    struct SwsContext* swsCtx = nullptr;
    uint8_t* rgbBuffer = nullptr;

    int sockfd = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in servaddr {};
    servaddr.sin_family = AF_INET;
    servaddr.sin_port = htons(opt.port);
    servaddr.sin_addr.s_addr = INADDR_ANY;
    if (sockfd < 0 || bind(sockfd, (struct sockaddr*)&servaddr, sizeof(servaddr)) < 0) {
        perror("bind failed");
        return;
    }
    // Bigger receive buffer: a keyframe arrives as a burst of chunks.
    int rcvbuf = 4 * 1024 * 1024;
    setsockopt(sockfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    std::cout << "Aether client: listening on UDP port " << opt.port << "..." << std::endl;

    std::vector<uint8_t> buffer(BUFFER_SIZE);
    // Reassembly state for the frame currently arriving.
    bool haveFrame = false;
    uint32_t curId = 0;
    uint16_t curCount = 0, curReceived = 0;
    std::vector<std::vector<uint8_t>> chunks;
    std::vector<bool> got;
    long decoded = 0, assembled = 0, dropped = 0;
    auto start = std::chrono::steady_clock::now();
    bool stop = false;

    while (!stop) {
        ssize_t n = recv(sockfd, buffer.data(), buffer.size(), 0);
        if (n < 0) { perror("recv failed"); break; }
        if ((size_t)n < CHUNK_HEADER) continue;
        uint32_t id = getU32(buffer.data());
        uint16_t idx = getU16(buffer.data() + 4);
        uint16_t count = getU16(buffer.data() + 6);
        if (count == 0 || idx >= count) continue;

        if (!haveFrame || id != curId) {
            if (haveFrame && (int32_t)(id - curId) < 0) continue;  // stale chunk from an older frame
            if (haveFrame && curReceived < curCount) dropped++;      // previous frame never completed
            haveFrame = true;
            curId = id; curCount = count; curReceived = 0;
            chunks.assign(count, {});
            got.assign(count, false);
        }
        if (count != curCount || got[idx]) continue;
        chunks[idx].assign(buffer.begin() + CHUNK_HEADER, buffer.begin() + n);
        got[idx] = true;
        if (++curReceived < curCount) continue;

        // Frame complete: hand the whole H.264 packet to the decoder.
        size_t total = 0;
        for (auto& c : chunks) total += c.size();
        av_packet_unref(packet);
        if (av_new_packet(packet, (int)total) < 0) break;
        size_t off = 0;
        for (auto& c : chunks) { std::memcpy(packet->data + off, c.data(), c.size()); off += c.size(); }
        assembled++;

        if (avcodec_send_packet(codecCtx, packet) != 0) continue;
        while (avcodec_receive_frame(codecCtx, frame) == 0) {
            decoded++;
            if (decoded == 1 || decoded % 30 == 0) {
                double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
                std::cout << "Decoded " << decoded << " frames (" << frame->width << "x" << frame->height
                          << "), " << dropped << " incomplete dropped, " << secs << " s" << std::endl;
            }
#ifdef AETHER_WITH_OPENCV
            if (display) {
                if (!swsCtx) {
                    swsCtx = sws_getContext(frame->width, frame->height, (AVPixelFormat)frame->format,
                                            frame->width, frame->height, AV_PIX_FMT_BGR24,
                                            SWS_BILINEAR, nullptr, nullptr, nullptr);
                    int numBytes = av_image_get_buffer_size(AV_PIX_FMT_BGR24, frame->width, frame->height, 1);
                    rgbBuffer = (uint8_t*)av_malloc(numBytes);
                    av_image_fill_arrays(rgbFrame->data, rgbFrame->linesize, rgbBuffer, AV_PIX_FMT_BGR24,
                                         frame->width, frame->height, 1);
                }
                sws_scale(swsCtx, frame->data, frame->linesize, 0, frame->height, rgbFrame->data, rgbFrame->linesize);
                cv::Mat img(frame->height, frame->width, CV_8UC3, rgbFrame->data[0], rgbFrame->linesize[0]);
                cv::imshow("Aether Client Stream", img);
                if (cv::waitKey(1) == 27) stop = true;  // ESC
            }
#endif
            if (opt.maxFrames > 0 && decoded >= opt.maxFrames) stop = true;
        }
    }
    std::cout << "Client done: " << assembled << " frames reassembled, " << decoded
              << " decoded, " << dropped << " incomplete dropped." << std::endl;

    av_packet_free(&packet);
    av_frame_free(&frame);
    av_frame_free(&rgbFrame);
    avcodec_free_context(&codecCtx);
    if (rgbBuffer) av_free(rgbBuffer);
    if (swsCtx) sws_freeContext(swsCtx);
    close(sockfd);
}
#endif

static void usage() {
    std::cerr <<
        "Usage:\n"
        "  AetherClient --host <client_ip> [--port N] [--size WxH] [--fps N] [--frames N]\n"
        "  AetherClient --client [--port N] [--headless] [--frames N]\n"
        "\n"
        "The host encodes frames (Linux: a test pattern) as H.264 and sends them over\n"
        "UDP to <client_ip>:<port>. The client listens on <port> (default 5000),\n"
        "reassembles, decodes, and shows them (if built with OpenCV) or logs them.\n";
}

int main(int argc, char* argv[]) {
    if (argc < 2) { usage(); return 1; }
    std::string mode = argv[1];

    auto intArg = [&](int& i, const char* name) -> long {
        if (i + 1 >= argc) { std::cerr << name << " needs a value\n"; std::exit(1); }
        return std::strtol(argv[++i], nullptr, 10);
    };

    if (mode == "--host") {
        if (argc < 3 || argv[2][0] == '-') {
            std::cerr << "--host needs the client's IP address, e.g. --host 127.0.0.1\n";
            return 1;
        }
        HostOptions opt;
        opt.destIp = argv[2];
        for (int i = 3; i < argc; i++) {
            std::string a = argv[i];
            if (a == "--port") opt.port = (int)intArg(i, "--port");
            else if (a == "--fps") opt.fps = (int)intArg(i, "--fps");
            else if (a == "--frames") opt.maxFrames = intArg(i, "--frames");
            else if (a == "--size" && i + 1 < argc && std::sscanf(argv[++i], "%dx%d", &opt.width, &opt.height) == 2) {}
            else { usage(); return 1; }
        }
        if (opt.fps <= 0 || opt.width <= 0 || opt.height <= 0 || opt.width % 2 || opt.height % 2) {
            std::cerr << "fps must be > 0 and size must be positive even numbers\n";
            return 1;
        }
        runHost(opt);
    } else if (mode == "--client") {
#ifdef _WIN32
        std::cerr << "The client is Linux-only for now.\n";
        return 1;
#else
        ClientOptions opt;
        for (int i = 2; i < argc; i++) {
            std::string a = argv[i];
            if (a == "--port") opt.port = (int)intArg(i, "--port");
            else if (a == "--headless") opt.headless = true;
            else if (a == "--frames") opt.maxFrames = intArg(i, "--frames");
            else if (i == 2 && a[0] != '-') {
                // Older invocations passed the host IP here; the client only listens.
                std::cerr << "Note: --client no longer takes a host IP (the host sends to the client). Ignoring " << a << "\n";
            }
            else { usage(); return 1; }
        }
        runClient(opt);
#endif
    } else {
        usage();
        return 1;
    }
    return 0;
}
