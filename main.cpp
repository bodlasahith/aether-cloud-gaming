#include <iostream>
#include <thread>
#include <chrono>
#include <vector>
#include <string>
#include <cstring>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cerrno>
#include <algorithm>
#include <map>
#include <deque>
#include <random>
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
    #include <poll.h>
#endif

// Linux screen capture through FFmpeg's x11grab device (libavdevice). CMake
// defines AETHER_WITH_X11GRAB when libavdevice is found.
#ifdef AETHER_WITH_X11GRAB
extern "C" {
#include <libavdevice/avdevice.h>
}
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
//   [frame_id u32][chunk_index u16][chunk_count u16][capture_us u64][payload <= CHUNK_PAYLOAD]
// all big-endian. capture_us is the host's wall clock (microseconds since the
// Unix epoch) when the frame was captured; the client subtracts it from its own
// clock after decoding to get capture-to-decode latency. That number is exact
// on one machine and as good as the clock sync (NTP/chrony) across two.
// The client reassembles a frame once every chunk arrived and drops frames
// that are incomplete when a newer frame_id shows up.
//
// Loss recovery. H.264 P-frames reference the frame before them, so after a
// lost frame every later frame decodes against a missing reference (smeared,
// blocky video) until the next keyframe. The client therefore stops feeding
// the decoder after a loss (the picture freezes instead of smearing) and sends
// a keyframe request back to the address the chunks came from:
//   [magic "AKFR" 4 bytes][last_frame_id u32]
// It repeats the request every KEYFRAME_REQUEST_INTERVAL_MS until a keyframe
// arrives. The host polls its socket between frames and encodes the next frame
// as an IDR frame. A client that joins mid-stream asks for one the same way.
//
// Retransmission (NACK). A keyframe costs a freeze of at least one round trip
// plus a frame interval and a bitrate spike, which is a lot for one lost
// 1200-byte chunk. So the client first asks for the missing chunks:
//   [magic "ANAK" 4 bytes][frame_id u32][n u16][chunk_index u16 * n]
// n == NACK_WHOLE_FRAME (0xFFFF, no indices follow) means "every chunk of
// this frame" (the whole frame went missing, so the client doesn't know its
// chunk count). The host keeps the last HOST_HISTORY_FRAMES encoded frames and
// resends those chunks unchanged. The client delivers frames to the decoder
// strictly in order and holds later frames while a gap is being repaired; if
// a frame is still incomplete NACK_WAIT_MS after a newer one showed up
// (--nack-wait; raised to 2.5 round trips once the client has measured one, so
// a lost resend can be asked for again, capped at NACK_WAIT_MAX_MS), it gives
// up on it and falls back to the keyframe request.
// ---------------------------------------------------------------------------
const size_t CHUNK_HEADER = 16;
const size_t CHUNK_PAYLOAD = 1200;
const char KEYFRAME_REQUEST_MAGIC[4] = {'A', 'K', 'F', 'R'};
const size_t KEYFRAME_REQUEST_SIZE = 8;
const int KEYFRAME_REQUEST_INTERVAL_MS = 100;
const char NACK_MAGIC[4] = {'A', 'N', 'A', 'K'};
const size_t NACK_HEADER = 10;
const uint16_t NACK_WHOLE_FRAME = 0xFFFF;
const size_t NACK_MAX_INDICES = 500;      // keeps a NACK under ~1 KB
const size_t HOST_HISTORY_FRAMES = 32;    // ~1 s at 30 fps
const int NACK_WAIT_MS = 60;              // default --nack-wait (minimum hold)
const int NACK_WAIT_MAX_MS = 250;         // cap on the RTT-adapted hold
const int NACK_RETRY_MS = 20;             // re-ask for the same chunks after this
const int NACK_MAX_TRIES = 3;
const uint32_t MAX_PENDING_FRAMES = 64;   // reorder window on the client

static void putU32(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void putU16(uint8_t* p, uint16_t v) { p[0] = v >> 8; p[1] = v; }
static uint32_t getU32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
static uint16_t getU16(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }
static void putU64(uint8_t* p, uint64_t v) { putU32(p, uint32_t(v >> 32)); putU32(p + 4, uint32_t(v)); }
static uint64_t getU64(const uint8_t* p) { return (uint64_t(getU32(p)) << 32) | getU32(p + 4); }

struct HostOptions {
    std::string destIp;
    int port = DEFAULT_PORT;
    int width = 1280, height = 720, fps = 30;
    long maxFrames = -1;  // -1 = run forever
    std::string capture = "test";  // "test" (moving pattern) or "x11" (Linux screen)
    std::string display;           // X display for x11 capture, default $DISPLAY
    bool keyframeRequests = true;  // honour client keyframe requests (--no-recovery turns off)
    bool retransmit = true;        // answer NACKs from the history (--no-recovery turns off)
};

struct ClientOptions {
    int port = DEFAULT_PORT;
    bool headless = false;
    long maxFrames = -1;  // exit after this many decoded frames
    std::string snapshot; // write the last decoded frame here as a PPM image
    double lossPct = 0;   // simulate packet loss: drop this % of received datagrams
    unsigned lossSeed = 1;
    bool recovery = true; // freeze + request a keyframe after a loss (--no-recovery: old behaviour)
    bool nack = true;     // ask for missing chunks before giving up on a frame (--no-nack)
    int nackWaitMs = NACK_WAIT_MS;
    int rttMs = 0;        // simulate network delay: hold every received datagram this long (--rtt)
    int idleTimeoutS = 0; // stop once no datagram arrived for this long (0 = wait forever)
};

// True if an Annex-B H.264 packet contains an IDR slice (NAL type 5), i.e. it
// can be decoded without any earlier frame.
static bool containsIdr(const uint8_t* d, size_t n) {
    for (size_t i = 0; i + 3 < n; i++) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            if ((d[i + 3] & 0x1F) == 5) return true;
            i += 2;
        }
    }
    return false;
}

static void sortedStats(std::vector<double> v, double& median, double& p95, double& mx) {
    std::sort(v.begin(), v.end());
    auto pct = [&](double q) { return v[std::min(v.size() - 1, (size_t)(q * v.size()))]; };
    median = pct(0.5); p95 = pct(0.95); mx = v.back();
}

// Save a decoded frame as a binary PPM (RGB24), for checking what arrived.
static bool writePPM(const AVFrame* f, const std::string& path) {
    SwsContext* sws = sws_getContext(f->width, f->height, (AVPixelFormat)f->format,
                                     f->width, f->height, AV_PIX_FMT_RGB24, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws) return false;
    std::vector<uint8_t> rgb((size_t)f->width * f->height * 3);
    uint8_t* dst[1] = { rgb.data() };
    int dstStride[1] = { f->width * 3 };
    sws_scale(sws, f->data, f->linesize, 0, f->height, dst, dstStride);
    sws_freeContext(sws);
    FILE* out = std::fopen(path.c_str(), "wb");
    if (!out) return false;
    std::fprintf(out, "P6\n%d %d\n255\n", f->width, f->height);
    bool ok = std::fwrite(rgb.data(), 1, rgb.size(), out) == rgb.size();
    std::fclose(out);
    return ok;
}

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
    // A frame marked AV_PICTURE_TYPE_I (keyframe request) becomes an IDR frame.
    av_opt_set(c->priv_data, "forced-idr", "1", 0);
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

#ifdef AETHER_WITH_X11GRAB
// Grabs the X11 screen with FFmpeg's x11grab device and converts each frame
// (BGR0 or similar) to YUV420P at the encoder's size.
class X11Capture {
public:
    bool open(const std::string& display, int outW, int outH, int fps) {
        outW_ = outW; outH_ = outH;
        avdevice_register_all();
        const AVInputFormat* ifmt = av_find_input_format("x11grab");
        if (!ifmt) { std::cerr << "FFmpeg was built without x11grab" << std::endl; return false; }
        AVDictionary* o = nullptr;
        av_dict_set(&o, "framerate", std::to_string(fps).c_str(), 0);
        av_dict_set(&o, "draw_mouse", "1", 0);
        // No video_size: x11grab captures the whole screen.
        int ret = avformat_open_input(&fmt_, display.c_str(), ifmt, &o);
        av_dict_free(&o);
        if (ret < 0) {
            char err[128]; av_strerror(ret, err, sizeof(err));
            std::cerr << "Could not open X display '" << display << "': " << err << std::endl;
            return false;
        }
        stream_ = av_find_best_stream(fmt_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (stream_ < 0) { std::cerr << "x11grab: no video stream" << std::endl; return false; }
        AVCodecParameters* par = fmt_->streams[stream_]->codecpar;
        const AVCodec* codec = avcodec_find_decoder(par->codec_id);
        dec_ = codec ? avcodec_alloc_context3(codec) : nullptr;
        if (!dec_ || avcodec_parameters_to_context(dec_, par) < 0 || avcodec_open2(dec_, codec, nullptr) < 0) {
            std::cerr << "x11grab: could not open raw video decoder" << std::endl;
            return false;
        }
        pkt_ = av_packet_alloc();
        raw_ = av_frame_alloc();
        std::cout << "Capture: X11 " << display << " (" << par->width << "x" << par->height
                  << ", scaled to " << outW << "x" << outH << ")" << std::endl;
        return pkt_ && raw_;
    }

    AVFrame* grab() {
        while (true) {
            int ret = av_read_frame(fmt_, pkt_);
            if (ret < 0) { std::cerr << "x11grab: read failed" << std::endl; return nullptr; }
            if (pkt_->stream_index != stream_) { av_packet_unref(pkt_); continue; }
            ret = avcodec_send_packet(dec_, pkt_);
            av_packet_unref(pkt_);
            if (ret < 0) return nullptr;
            if (avcodec_receive_frame(dec_, raw_) == 0) break;
        }
        sws_ = sws_getCachedContext(sws_, raw_->width, raw_->height, (AVPixelFormat)raw_->format,
                                    outW_, outH_, AV_PIX_FMT_YUV420P, SWS_BILINEAR, nullptr, nullptr, nullptr);
        AVFrame* out = av_frame_alloc();
        if (!sws_ || !out) { av_frame_free(&out); av_frame_unref(raw_); return nullptr; }
        out->format = AV_PIX_FMT_YUV420P;
        out->width = outW_;
        out->height = outH_;
        if (av_frame_get_buffer(out, 32) < 0) { av_frame_free(&out); av_frame_unref(raw_); return nullptr; }
        sws_scale(sws_, raw_->data, raw_->linesize, 0, raw_->height, out->data, out->linesize);
        av_frame_unref(raw_);
        return out;
    }

    ~X11Capture() {
        if (sws_) sws_freeContext(sws_);
        av_frame_free(&raw_);
        av_packet_free(&pkt_);
        avcodec_free_context(&dec_);
        if (fmt_) avformat_close_input(&fmt_);
    }

private:
    AVFormatContext* fmt_ = nullptr;
    AVCodecContext* dec_ = nullptr;
    SwsContext* sws_ = nullptr;
    AVPacket* pkt_ = nullptr;
    AVFrame* raw_ = nullptr;
    int stream_ = -1, outW_ = 0, outH_ = 0;
};
#endif

// One encoded frame as sent, kept so lost chunks can be resent.
struct SentFrame {
    uint32_t id;
    uint64_t captureUs;
    std::vector<uint8_t> data;
};

static size_t chunkCount(size_t size) { return (size + CHUNK_PAYLOAD - 1) / CHUNK_PAYLOAD; }

// Send chunk i of an encoded frame. Returns false on a socket error.
static bool sendChunk(int sock, const sockaddr_in& destAddr, uint32_t frameId, uint64_t captureUs,
                      const uint8_t* data, size_t size, size_t i) {
    size_t count = chunkCount(size);
    size_t off = i * CHUNK_PAYLOAD;
    size_t len = std::min(CHUNK_PAYLOAD, size - off);
    uint8_t dgram[CHUNK_HEADER + CHUNK_PAYLOAD];
    putU32(dgram, frameId);
    putU16(dgram + 4, (uint16_t)i);
    putU16(dgram + 6, (uint16_t)count);
    putU64(dgram + 8, captureUs);
    std::memcpy(dgram + CHUNK_HEADER, data + off, len);
    if (sendto(sock, (const char*)dgram, (int)(CHUNK_HEADER + len), 0,
               (const struct sockaddr*)&destAddr, sizeof(destAddr)) < 0) {
        perror("sendto");
        return false;
    }
    return true;
}

// Split one encoded packet into chunks and send them. Returns false on a socket error.
bool sendChunked(int sock, const sockaddr_in& destAddr, uint32_t frameId, uint64_t captureUs,
                 const uint8_t* data, size_t size) {
    size_t count = chunkCount(size);
    if (count == 0 || count > 0xFFFF) {
        std::cerr << "Encoded frame too large to send (" << size << " bytes)" << std::endl;
        return false;
    }
    for (size_t i = 0; i < count; i++)
        if (!sendChunk(sock, destAddr, frameId, captureUs, data, size, i)) return false;
    return true;
}

// Encode the captured frame (or flush with frame == nullptr) and send every
// packet the encoder produces. captureTimes maps frame pts -> capture time (us)
// so each packet carries the capture time of the frame it encodes. Returns the
// number of packets sent, or -1.
int encodeAndSendFrame(AVFrame* frame, AVCodecContext* enc_ctx, int sock, const sockaddr_in& destAddr,
                       uint32_t& nextFrameId, std::map<int64_t, int64_t>& captureTimes,
                       std::deque<SentFrame>* history) {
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
        uint64_t captureUs = 0;
        auto it = captureTimes.find(pkt->pts);
        if (it != captureTimes.end()) {
            captureUs = (uint64_t)it->second;
            captureTimes.erase(captureTimes.begin(), std::next(it));  // drop this and any older entries
        }
        uint32_t id = nextFrameId++;
        bool ok = sendChunked(sock, destAddr, id, captureUs, pkt->data, pkt->size);
        if (ok && history) {
            history->push_back({id, captureUs, std::vector<uint8_t>(pkt->data, pkt->data + pkt->size)});
            while (history->size() > HOST_HISTORY_FRAMES) history->pop_front();
        }
        av_packet_unref(pkt);
        if (!ok) { sent = -1; break; }
        sent++;
    }
    av_packet_free(&pkt);
    return sent;
}

bool runHost(const HostOptions& opt) {
    std::cout << "Aether host: streaming to " << opt.destIp << ":" << opt.port << std::endl;

    AVCodecContext* encoder = initEncoder(opt.width, opt.height, opt.fps);
    if (!encoder) {
        std::cerr << "Failed to initialize encoder" << std::endl;
        return false;
    }

    struct sockaddr_in destAddr;
    int sock = initUDPSocket(destAddr, opt.destIp, opt.port);
    if (sock < 0) {
        avcodec_free_context(&encoder);
        std::cerr << "Failed to initialize UDP socket" << std::endl;
        return false;
    }

#ifdef AETHER_WITH_X11GRAB
    X11Capture x11;
    bool useX11 = opt.capture == "x11";
    if (useX11 && !x11.open(opt.display, opt.width, opt.height, opt.fps)) {
        avcodec_free_context(&encoder);
        return false;
    }
#else
    const bool useX11 = false;
    if (opt.capture == "x11") {
        std::cerr << "This build has no X11 capture (libavdevice not found at build time)." << std::endl;
        avcodec_free_context(&encoder);
        return false;
    }
#endif
    if (!useX11) std::cout << "Capture: test pattern" << std::endl;

    uint32_t nextFrameId = 0;
    std::map<int64_t, int64_t> captureTimes;
    bool captureFailed = false;
    bool forceKeyframe = false;
    long keyframeRequests = 0, forcedKeyframes = 0;
    long lastForcedAt = -1000;
    std::deque<SentFrame> history;
    long nacksReceived = 0, chunksResent = 0, chunksUnavailable = 0;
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

        AVFrame* frame = nullptr;
#ifdef AETHER_WITH_X11GRAB
        if (useX11) frame = x11.grab();
        else
#endif
        frame = captureFrame(opt.width, opt.height);
        if (frame) {
            frame->pts = n;
            captureTimes[n] = av_gettime();  // wall clock, us since epoch
            // At most one forced keyframe every 3 frames: a burst of requests
            // for the same loss shouldn't turn the stream into all-IDR.
            if (forceKeyframe && n - lastForcedAt >= 3) {
                frame->pict_type = AV_PICTURE_TYPE_I;
                forceKeyframe = false;
                lastForcedAt = n;
                forcedKeyframes++;
            }
        }
        if (!frame) {
            std::cerr << "Failed to capture frame" << std::endl;
            captureFailed = true;
            break;
        }
        // NOTE: the Windows capture path produces BGRA; it still needs an
        // sws_scale conversion to YUV420P before this encoder will accept it.
        encodeAndSendFrame(frame, encoder, sock, destAddr, nextFrameId, captureTimes,
                           opt.retransmit ? &history : nullptr);
        av_frame_free(&frame);

        nextTick += frameInterval;
#ifndef _WIN32
        // Until the next frame is due, answer requests from the client. They
        // arrive on the socket we send from; only the client we stream to may
        // ask. NACKs are answered right away (that's what keeps a repaired
        // frame's delay near one round trip); a keyframe request applies to
        // the next frame.
        while (opt.keyframeRequests || opt.retransmit) {
            auto now = std::chrono::steady_clock::now();
            if (now >= nextTick) break;
            int waitMs = (int)std::chrono::duration_cast<std::chrono::milliseconds>(nextTick - now).count();
            pollfd pfd {sock, POLLIN, 0};
            if (poll(&pfd, 1, std::max(waitMs, 1)) <= 0) continue;
            uint8_t req[1500];
            sockaddr_in from {};
            socklen_t fromLen = sizeof(from);
            ssize_t r;
            while ((r = recvfrom(sock, req, sizeof(req), MSG_DONTWAIT, (sockaddr*)&from, &fromLen)) >= 0) {
                fromLen = sizeof(from);
                if (from.sin_addr.s_addr != destAddr.sin_addr.s_addr || r < 4) continue;
                if (opt.keyframeRequests && (size_t)r == KEYFRAME_REQUEST_SIZE &&
                    std::memcmp(req, KEYFRAME_REQUEST_MAGIC, 4) == 0) {
                    keyframeRequests++;
                    forceKeyframe = true;
                } else if (opt.retransmit && (size_t)r >= NACK_HEADER && std::memcmp(req, NACK_MAGIC, 4) == 0) {
                    nacksReceived++;
                    uint32_t id = getU32(req + 4);
                    uint16_t n = getU16(req + 8);
                    const SentFrame* f = nullptr;
                    for (auto& h : history) if (h.id == id) { f = &h; break; }
                    if (!f) { chunksUnavailable++; continue; }  // too old, or never sent
                    size_t count = chunkCount(f->data.size());
                    if (n == NACK_WHOLE_FRAME) {
                        for (size_t i = 0; i < count; i++)
                            if (sendChunk(sock, destAddr, f->id, f->captureUs, f->data.data(), f->data.size(), i))
                                chunksResent++;
                    } else {
                        if (NACK_HEADER + 2 * (size_t)n > (size_t)r) continue;  // truncated
                        for (uint16_t k = 0; k < n; k++) {
                            uint16_t i = getU16(req + NACK_HEADER + 2 * k);
                            if (i < count &&
                                sendChunk(sock, destAddr, f->id, f->captureUs, f->data.data(), f->data.size(), i))
                                chunksResent++;
                        }
                    }
                }
            }
        }
#endif
        std::this_thread::sleep_until(nextTick);
    }
    encodeAndSendFrame(nullptr, encoder, sock, destAddr, nextFrameId, captureTimes, nullptr);  // flush
    std::cout << "Host done: sent " << nextFrameId << " encoded frames, " << keyframeRequests
              << " keyframe requests received, " << forcedKeyframes << " keyframes forced, "
              << nacksReceived << " NACKs received, " << chunksResent << " chunks resent, "
              << chunksUnavailable << " NACKs for frames no longer in history." << std::endl;

    avcodec_free_context(&encoder);
#ifdef _WIN32
    closesocket(sock);
    WSACleanup();
#else
    close(sock);
#endif
    return !captureFailed;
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
    using clock = std::chrono::steady_clock;
    // Reassembly. Frames are delivered to the decoder strictly in frame_id
    // order; `pending` holds frames still arriving (or waiting behind a gap).
    // A frame known to exist only because a newer id arrived has count == 0.
    struct Assembly {
        uint16_t count = 0, received = 0;
        uint64_t captureUs = 0;
        std::vector<std::vector<uint8_t>> chunks;
        std::vector<bool> got;
        std::vector<uint8_t> asks;      // how many NACKs included this chunk
        std::vector<clock::time_point> chunkAskedAt;  // when it was first asked for
        clock::time_point wholeAskedAt {};
        uint16_t maxIdx = 0;            // highest chunk index seen so far
        bool late = false;              // a newer frame has arrived while this one is incomplete
        clock::time_point lateSince {}, lastNack {};
        int nacks = 0;
    };
    std::map<uint32_t, Assembly> pending;
    bool started = false;
    uint32_t nextId = 0;     // next frame to hand to the decoder
    uint32_t newestId = 0;   // newest frame_id seen
    std::vector<double> latenciesMs;  // capture (host clock) -> decoded (client clock)
    long decoded = 0, assembled = 0, dropped = 0, missing = 0;
    auto start = clock::now();
    bool stop = false;

    // Loss simulation (--loss): drop received datagrams at random, before reassembly.
    std::mt19937 rng(opt.lossSeed);
    std::uniform_real_distribution<double> uni(0.0, 100.0);
    long datagrams = 0, simulatedDrops = 0;

    // Loss recovery state. "broken" = the decoder's reference chain is missing a
    // frame, so only a keyframe can be decoded correctly. The stream starts
    // broken (nothing decoded yet) but that isn't counted as a loss.
    bool broken = true, startup = true;
    clock::time_point brokenSince = clock::now(), lastRequest {}, lastDatagram {};
    std::vector<double> recoveryMs;   // loss detected -> next correct frame decoded
    double firstFrameMs = -1;         // first datagram -> first decoded frame
    clock::time_point firstDatagram {};
    long lossEvents = 0, skipped = 0, damaged = 0, requestsSent = 0;
    // Retransmission stats.
    long nacksSent = 0, chunksRequested = 0, wholeRequested = 0, duplicates = 0, repaired = 0;
    std::vector<double> repairMs;     // frame became late -> frame complete
    // Smoothed round trip (NACK sent -> a resent chunk arrives), so a NACK is
    // repeated only once its answer is overdue, not every NACK_RETRY_MS.
    double srttMs = 0;
    sockaddr_in hostAddr {};
    bool haveHostAddr = false;
    const bool useNack = opt.recovery && opt.nack;
    auto nackWait = [&]() {
        if (!useNack) return std::chrono::milliseconds(0);
        double ms = opt.nackWaitMs;
        if (ms > 0) ms = std::min<double>(std::max(ms, 2.5 * srttMs), std::max(NACK_WAIT_MAX_MS, opt.nackWaitMs));
        return std::chrono::milliseconds((int)ms);
    };
    auto markLoss = [&]() {
        if (!broken) { broken = true; lossEvents++; brokenSince = clock::now(); lastRequest = {}; }
    };
    auto maybeRequestKeyframe = [&](uint32_t lastId) {
        if (!opt.recovery || !broken || !haveHostAddr) return;
        auto now = clock::now();
        if (now - lastRequest < std::chrono::milliseconds(KEYFRAME_REQUEST_INTERVAL_MS)) return;
        uint8_t req[KEYFRAME_REQUEST_SIZE];
        std::memcpy(req, KEYFRAME_REQUEST_MAGIC, 4);
        putU32(req + 4, lastId);
        if (sendto(sockfd, req, sizeof(req), 0, (sockaddr*)&hostAddr, sizeof(hostAddr)) == (ssize_t)sizeof(req))
            requestsSent++;
        lastRequest = now;
    };
    auto sendNack = [&](uint32_t id, const std::vector<uint16_t>& idx, bool whole) {
        if (!haveHostAddr) return;
        uint8_t req[NACK_HEADER + 2 * NACK_MAX_INDICES];
        std::memcpy(req, NACK_MAGIC, 4);
        putU32(req + 4, id);
        size_t n = whole ? 0 : std::min(idx.size(), NACK_MAX_INDICES);
        putU16(req + 8, whole ? NACK_WHOLE_FRAME : (uint16_t)n);
        for (size_t k = 0; k < n; k++) putU16(req + NACK_HEADER + 2 * k, idx[k]);
        size_t len = NACK_HEADER + 2 * n;
        if (sendto(sockfd, req, len, 0, (sockaddr*)&hostAddr, sizeof(hostAddr)) == (ssize_t)len) {
            nacksSent++;
            if (whole) wholeRequested++; else chunksRequested += (long)n;
        }
    };

    // Decode one complete frame (or skip it while frozen).
    auto deliver = [&](Assembly& a) {
        size_t total = 0;
        for (auto& c : a.chunks) total += c.size();
        av_packet_unref(packet);
        if (av_new_packet(packet, (int)total) < 0) { stop = true; return; }
        size_t off = 0;
        for (auto& c : a.chunks) { std::memcpy(packet->data + off, c.data(), c.size()); off += c.size(); }
        packet->pts = a.captureUs ? (int64_t)a.captureUs : AV_NOPTS_VALUE;
        assembled++;

        bool idr = containsIdr(packet->data, packet->size);
        if (broken && idr) {
            if (!startup) recoveryMs.push_back(std::chrono::duration<double, std::milli>(clock::now() - brokenSince).count());
            else firstFrameMs = std::chrono::duration<double, std::milli>(clock::now() - firstDatagram).count();
            broken = false; startup = false;
        } else if (broken) {
            if (opt.recovery) {
                // Freeze on the last good picture instead of decoding garbage.
                skipped++;
                maybeRequestKeyframe(nextId);
                return;
            }
            if (!startup) damaged++;  // decoded on a missing reference (old behaviour)
        }

        if (avcodec_send_packet(codecCtx, packet) != 0) return;
        while (avcodec_receive_frame(codecCtx, frame) == 0) {
            decoded++;
            double latencyMs = -1;
            if (frame->pts != AV_NOPTS_VALUE && frame->pts > 0) {
                latencyMs = (av_gettime() - frame->pts) / 1000.0;
                latenciesMs.push_back(latencyMs);
            }
            if (decoded == 1 || decoded % 30 == 0) {
                double secs = std::chrono::duration<double>(clock::now() - start).count();
                std::cout << "Decoded " << decoded << " frames (" << frame->width << "x" << frame->height
                          << "), " << dropped << " incomplete dropped, " << secs << " s";
                if (latencyMs >= 0) std::cout << ", latency " << latencyMs << " ms";
                std::cout << std::endl;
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
            if (stop && !opt.snapshot.empty()) {
                if (writePPM(frame, opt.snapshot)) std::cout << "Saved last frame to " << opt.snapshot << std::endl;
                else std::cerr << "Could not write " << opt.snapshot << std::endl;
            }
        }
    };

    // After every datagram and every poll timeout: mark frames behind the
    // newest one as late, ask for what they're missing, give up on frames that
    // waited too long, and deliver everything that's ready, in order.
    auto pump = [&]() {
        if (!started) return;
        auto now = clock::now();
        // Frames older than the newest one that aren't complete are late.
        for (uint32_t id = nextId; (int32_t)(id - newestId) < 0; id++) {
            Assembly& a = pending[id];  // creates a placeholder for a frame never seen
            if (a.count && a.received == a.count) continue;
            if (!a.late) { a.late = true; a.lateSince = now; }
        }
        // NACK: late frames, plus chunk gaps inside the newest frame.
        if (useNack) {
            for (auto& [id, a] : pending) {
                if (a.count && a.received == a.count) continue;
                bool gapInNewest = id == newestId && a.count && a.maxIdx + 1 > a.received;
                if (!a.late && !gapInNewest) continue;
                auto retry = std::chrono::milliseconds((int)std::max<double>(NACK_RETRY_MS, 1.25 * srttMs));
                if (a.nacks >= NACK_MAX_TRIES || now - a.lastNack < retry) continue;
                std::vector<uint16_t> want;
                if (a.count) {
                    uint16_t upTo = a.late ? a.count : a.maxIdx;  // newest frame: only below the highest seen
                    if (a.chunkAskedAt.empty()) a.chunkAskedAt.assign(a.count, a.wholeAskedAt);
                    for (uint16_t i = 0; i < upTo; i++)
                        if (!a.got[i]) {
                            want.push_back(i);
                            if (a.asks[i]++ == 0) a.chunkAskedAt[i] = now;
                        }
                    if (want.empty()) continue;
                }
                if (a.count == 0 && a.nacks == 0) a.wholeAskedAt = now;
                sendNack(id, want, a.count == 0);
                a.nacks++;
                a.lastNack = now;
            }
        }
        // Deliver in order; give up on the head frame once it has waited nackWait.
        while (!stop) {
            auto it = pending.find(nextId);
            if (it == pending.end()) break;
            Assembly& a = it->second;
            if (a.count && a.received == a.count) {
                if (a.late) {
                    repaired++;
                    repairMs.push_back(std::chrono::duration<double, std::milli>(now - a.lateSince).count());
                }
                deliver(a);
            } else if (a.late && now - a.lateSince >= nackWait()) {
                if (a.count) dropped++; else missing++;
                markLoss();
                maybeRequestKeyframe(nextId);
            } else {
                break;
            }
            pending.erase(it);
            nextId++;
        }
    };

    // One received datagram, after loss simulation and the --rtt delay.
    auto handleDatagram = [&](const uint8_t* d, size_t n, const sockaddr_in& from) {
        hostAddr = from;
        haveHostAddr = true;
        uint32_t id = getU32(d);
        uint16_t idx = getU16(d + 4);
        uint16_t count = getU16(d + 6);
        if (count == 0 || idx >= count) return;

        if (!started) { started = true; nextId = newestId = id; }
        if ((int32_t)(id - nextId) < 0) { duplicates++; return; }  // already delivered or given up
        if (id - nextId >= MAX_PENDING_FRAMES) {
            // Far ahead (host restarted, or a long outage): drop what's pending and resync.
            for (auto& [pid, a] : pending) { if (a.count) dropped++; else missing++; }
            pending.clear();
            markLoss();
            nextId = newestId = id;
        }
        if ((int32_t)(id - newestId) > 0) newestId = id;
        Assembly& a = pending[id];
        if (a.count == 0) {
            a.count = count;
            a.captureUs = getU64(d + 8);
            a.chunks.assign(count, {});
            a.got.assign(count, false);
            a.asks.assign(count, (uint8_t)a.nacks);  // a whole-frame NACK asked for every chunk
        }
        if (count != a.count || a.got[idx]) { duplicates++; return; }
        if (a.asks[idx] > 0) {
            // A resent chunk: round-trip sample measured from the first NACK that
            // asked for it. If a repeat NACK was the one answered, this
            // overestimates, which only makes repeats rarer until samples are clean.
            auto askedAt = a.chunkAskedAt.empty() ? a.wholeAskedAt : a.chunkAskedAt[idx];
            double sample = std::chrono::duration<double, std::milli>(clock::now() - askedAt).count();
            srttMs = srttMs == 0 ? sample : 0.875 * srttMs + 0.125 * sample;
        }
        a.chunks[idx].assign(d + CHUNK_HEADER, d + n);
        a.got[idx] = true;
        a.received++;
        a.maxIdx = std::max(a.maxIdx, idx);
        pump();
        if (broken) maybeRequestKeyframe(nextId);
    };
    // --rtt: datagrams wait here until their release time. Requests back to the
    // host go out immediately, so the whole round trip is simulated on this side.
    struct Delayed { clock::time_point at; std::vector<uint8_t> data; sockaddr_in from; };
    std::deque<Delayed> delayQ;
    const auto rtt = std::chrono::milliseconds(opt.rttMs);

    while (!stop) {
        // Wake up at least every few ms while something is waiting for repair,
        // so a frame is given up on time even if no datagram arrives.
        int timeoutMs = pending.empty() ? 100 : 5;
        if (!delayQ.empty()) {
            auto due = std::chrono::duration_cast<std::chrono::milliseconds>(delayQ.front().at - clock::now()).count();
            timeoutMs = (int)std::max<long long>(0, std::min<long long>(timeoutMs, due));
        }
        pollfd pfd {sockfd, POLLIN, 0};
        int pr = poll(&pfd, 1, timeoutMs);
        if (pr < 0 && errno != EINTR) { perror("poll failed"); break; }
        if (pr > 0) {
            sockaddr_in from {};
            socklen_t fromLen = sizeof(from);
            ssize_t n = recvfrom(sockfd, buffer.data(), buffer.size(), 0, (sockaddr*)&from, &fromLen);
            if (n < 0) { perror("recv failed"); break; }
            if ((size_t)n >= CHUNK_HEADER) {
                lastDatagram = clock::now();
                if (datagrams++ == 0) firstDatagram = lastDatagram;
                if (opt.lossPct > 0 && uni(rng) < opt.lossPct) simulatedDrops++;
                else if (opt.rttMs > 0) delayQ.push_back({lastDatagram + rtt, std::vector<uint8_t>(buffer.begin(), buffer.begin() + n), from});
                else handleDatagram(buffer.data(), (size_t)n, from);
            }
        }
        while (!stop && !delayQ.empty() && delayQ.front().at <= clock::now()) {
            Delayed dg = std::move(delayQ.front());
            delayQ.pop_front();
            handleDatagram(dg.data.data(), dg.data.size(), dg.from);
        }
        if (pr <= 0) {
            pump();
            maybeRequestKeyframe(nextId);
            if (opt.idleTimeoutS > 0 && datagrams > 0 && delayQ.empty() &&
                clock::now() - lastDatagram > std::chrono::seconds(opt.idleTimeoutS)) {
                std::cout << "No data for " << opt.idleTimeoutS << " s, stopping." << std::endl;
                break;
            }
        }
    }
    std::cout << "Client done: " << assembled << " frames reassembled, " << decoded
              << " decoded, " << dropped << " incomplete dropped, " << missing << " never arrived." << std::endl;
    if (opt.lossPct > 0)
        std::cout << "Simulated loss: dropped " << simulatedDrops << " of " << datagrams << " datagrams ("
                  << opt.lossPct << "% requested)" << std::endl;
    if (opt.rttMs > 0) std::cout << "Simulated round trip: " << opt.rttMs << " ms" << std::endl;
    if (firstFrameMs >= 0)
        std::cout << "Time to first picture: " << firstFrameMs << " ms after the first datagram" << std::endl;
    std::cout << "Loss recovery (" << (opt.recovery ? "freeze + keyframe request" : "off") << "): "
              << lossEvents << " losses, " << recoveryMs.size() << " recovered";
    if (!recoveryMs.empty()) {
        double med, p95, mx;
        sortedStats(recoveryMs, med, p95, mx);
        std::cout << ", time to a clean picture median " << med << " ms, p95 " << p95 << " ms, max " << mx << " ms";
    }
    if (opt.recovery) std::cout << "; " << skipped << " frames skipped while frozen, " << requestsSent << " keyframe requests sent";
    else std::cout << "; " << damaged << " frames decoded on a missing reference (visible artifacts)";
    std::cout << std::endl;
    if (useNack) {
        std::cout << "Retransmission (hold " << nackWait().count() << " ms): " << nacksSent << " NACKs sent ("
                  << chunksRequested << " chunks + " << wholeRequested << " whole frames asked for), "
                  << repaired << " late frames repaired, round trip ~" << srttMs << " ms";
        if (!repairMs.empty()) {
            double med, p95, mx;
            sortedStats(repairMs, med, p95, mx);
            std::cout << ", repair delay median " << med << " ms, p95 " << p95 << " ms, max " << mx << " ms";
        }
        std::cout << ", " << duplicates << " duplicate/late chunks ignored" << std::endl;
    }
    if (!latenciesMs.empty()) {
        double med, p95, mx;
        sortedStats(latenciesMs, med, p95, mx);
        std::cout << "Capture-to-decode latency over " << latenciesMs.size() << " frames: median "
                  << med << " ms, p95 " << p95 << " ms, max " << mx
                  << " ms (host clock vs client clock; exact on one machine, needs NTP across two)" << std::endl;
    }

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
        "               [--capture test|x11] [--display :0] [--no-recovery] [--no-retransmit]\n"
        "  AetherClient --client [--port N] [--headless] [--frames N] [--snapshot out.ppm]\n"
        "               [--loss PCT] [--loss-seed N] [--no-recovery] [--idle-timeout S]\n"
        "               [--no-nack] [--nack-wait MS] [--rtt MS]\n"
        "\n"
        "The host captures frames (a test pattern, or the X11 screen with --capture x11;\n"
        "--display defaults to $DISPLAY), encodes them as H.264 and sends them over\n"
        "UDP to <client_ip>:<port>. The client listens on <port> (default 5000),\n"
        "reassembles, decodes, and shows them (if built with OpenCV) or logs them.\n"
        "When chunks go missing the client first asks the host to resend them (NACK)\n"
        "and holds later frames for up to --nack-wait ms (default 60); --no-nack\n"
        "skips that. If the frame still can't be completed the client freezes and\n"
        "asks the host for a keyframe; --no-recovery (on both sides) turns both off\n"
        "and restores the old decode-through-loss behaviour (host --no-retransmit\n"
        "ignores NACKs only, to test the keyframe fallback). --loss PCT\n"
        "drops that share of received datagrams at random, and --rtt MS holds each\n"
        "received datagram MS ms (a simulated round trip), to test this locally.\n";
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
            else if (a == "--capture" && i + 1 < argc) opt.capture = argv[++i];
            else if (a == "--display" && i + 1 < argc) opt.display = argv[++i];
            else if (a == "--no-recovery") { opt.keyframeRequests = false; opt.retransmit = false; }
            else if (a == "--no-retransmit") opt.retransmit = false;
            else if (a == "--size" && i + 1 < argc && std::sscanf(argv[++i], "%dx%d", &opt.width, &opt.height) == 2) {}
            else { usage(); return 1; }
        }
        if (opt.fps <= 0 || opt.width <= 0 || opt.height <= 0 || opt.width % 2 || opt.height % 2) {
            std::cerr << "fps must be > 0 and size must be positive even numbers\n";
            return 1;
        }
        if (opt.capture != "test" && opt.capture != "x11") {
            std::cerr << "--capture must be 'test' or 'x11'\n";
            return 1;
        }
        if (opt.display.empty()) {
            const char* d = std::getenv("DISPLAY");
            opt.display = d ? d : ":0";
        }
        if (!runHost(opt)) return 1;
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
            else if (a == "--snapshot" && i + 1 < argc) opt.snapshot = argv[++i];
            else if (a == "--frames") opt.maxFrames = intArg(i, "--frames");
            else if (a == "--no-recovery") opt.recovery = false;
            else if (a == "--no-nack") opt.nack = false;
            else if (a == "--rtt") {
                opt.rttMs = (int)intArg(i, "--rtt");
                if (opt.rttMs < 0) { std::cerr << "--rtt must be >= 0\n"; return 1; }
            }
            else if (a == "--nack-wait") {
                opt.nackWaitMs = (int)intArg(i, "--nack-wait");
                if (opt.nackWaitMs < 0) { std::cerr << "--nack-wait must be >= 0\n"; return 1; }
            }
            else if (a == "--idle-timeout") opt.idleTimeoutS = (int)intArg(i, "--idle-timeout");
            else if (a == "--loss-seed") opt.lossSeed = (unsigned)intArg(i, "--loss-seed");
            else if (a == "--loss" && i + 1 < argc) {
                opt.lossPct = std::strtod(argv[++i], nullptr);
                if (opt.lossPct < 0 || opt.lossPct >= 100) { std::cerr << "--loss must be in [0, 100)\n"; return 1; }
            }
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
