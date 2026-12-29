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
// ---------------------------------------------------------------------------
const size_t CHUNK_HEADER = 16;
const size_t CHUNK_PAYLOAD = 1200;
const char KEYFRAME_REQUEST_MAGIC[4] = {'A', 'K', 'F', 'R'};
const size_t KEYFRAME_REQUEST_SIZE = 8;
const int KEYFRAME_REQUEST_INTERVAL_MS = 100;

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
};

struct ClientOptions {
    int port = DEFAULT_PORT;
    bool headless = false;
    long maxFrames = -1;  // exit after this many decoded frames
    std::string snapshot; // write the last decoded frame here as a PPM image
    double lossPct = 0;   // simulate packet loss: drop this % of received datagrams
    unsigned lossSeed = 1;
    bool recovery = true; // freeze + request a keyframe after a loss (--no-recovery: old behaviour)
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

// Split one encoded packet into chunks and send them. Returns false on a socket error.
bool sendChunked(int sock, const sockaddr_in& destAddr, uint32_t frameId, uint64_t captureUs,
                 const uint8_t* data, size_t size) {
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
        putU64(dgram + 8, captureUs);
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
// packet the encoder produces. captureTimes maps frame pts -> capture time (us)
// so each packet carries the capture time of the frame it encodes. Returns the
// number of packets sent, or -1.
int encodeAndSendFrame(AVFrame* frame, AVCodecContext* enc_ctx, int sock, const sockaddr_in& destAddr,
                       uint32_t& nextFrameId, std::map<int64_t, int64_t>& captureTimes) {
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
        bool ok = sendChunked(sock, destAddr, nextFrameId++, captureUs, pkt->data, pkt->size);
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
        encodeAndSendFrame(frame, encoder, sock, destAddr, nextFrameId, captureTimes);
        av_frame_free(&frame);

#ifndef _WIN32
        // Keyframe requests from the client arrive on the socket we send from.
        // Only the client we stream to may ask.
        if (opt.keyframeRequests) {
            uint8_t req[64];
            sockaddr_in from {};
            socklen_t fromLen = sizeof(from);
            ssize_t r;
            while ((r = recvfrom(sock, req, sizeof(req), MSG_DONTWAIT, (sockaddr*)&from, &fromLen)) >= 0) {
                if ((size_t)r == KEYFRAME_REQUEST_SIZE && std::memcmp(req, KEYFRAME_REQUEST_MAGIC, 4) == 0 &&
                    from.sin_addr.s_addr == destAddr.sin_addr.s_addr) {
                    keyframeRequests++;
                    forceKeyframe = true;
                }
                fromLen = sizeof(from);
            }
        }
#endif

        nextTick += frameInterval;
        std::this_thread::sleep_until(nextTick);
    }
    encodeAndSendFrame(nullptr, encoder, sock, destAddr, nextFrameId, captureTimes);  // flush
    std::cout << "Host done: sent " << nextFrameId << " encoded frames, " << keyframeRequests
              << " keyframe requests received, " << forcedKeyframes << " keyframes forced." << std::endl;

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
    if (opt.idleTimeoutS > 0) {
        timeval tv {opt.idleTimeoutS, 0};
        setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }
    std::cout << "Aether client: listening on UDP port " << opt.port << "..." << std::endl;

    std::vector<uint8_t> buffer(BUFFER_SIZE);
    // Reassembly state for the frame currently arriving.
    bool haveFrame = false;
    uint32_t curId = 0;
    uint16_t curCount = 0, curReceived = 0;
    uint64_t curCaptureUs = 0;
    std::vector<std::vector<uint8_t>> chunks;
    std::vector<bool> got;
    std::vector<double> latenciesMs;  // capture (host clock) -> decoded (client clock)
    long decoded = 0, assembled = 0, dropped = 0, missing = 0;
    auto start = std::chrono::steady_clock::now();
    bool stop = false;

    // Loss simulation (--loss): drop received datagrams at random, before reassembly.
    std::mt19937 rng(opt.lossSeed);
    std::uniform_real_distribution<double> uni(0.0, 100.0);
    long datagrams = 0, simulatedDrops = 0;

    // Loss recovery state. "broken" = the decoder's reference chain is missing a
    // frame, so only a keyframe can be decoded correctly. The stream starts
    // broken (nothing decoded yet) but that isn't counted as a loss.
    using clock = std::chrono::steady_clock;
    bool broken = true, startup = true;
    clock::time_point brokenSince = clock::now(), lastRequest {};
    std::vector<double> recoveryMs;   // loss detected -> next correct frame decoded
    double firstFrameMs = -1;         // first datagram -> first decoded frame
    clock::time_point firstDatagram {};
    long lossEvents = 0, skipped = 0, damaged = 0, requestsSent = 0;
    sockaddr_in hostAddr {};
    bool haveHostAddr = false;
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

    while (!stop) {
        sockaddr_in from {};
        socklen_t fromLen = sizeof(from);
        ssize_t n = recvfrom(sockfd, buffer.data(), buffer.size(), 0, (sockaddr*)&from, &fromLen);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && opt.idleTimeoutS > 0) {
            if (datagrams == 0) continue;  // still waiting for the host to start
            std::cout << "No data for " << opt.idleTimeoutS << " s, stopping." << std::endl;
            break;
        }
        if (n < 0) { perror("recv failed"); break; }
        if ((size_t)n < CHUNK_HEADER) continue;
        if (datagrams++ == 0) firstDatagram = clock::now();
        if (opt.lossPct > 0 && uni(rng) < opt.lossPct) { simulatedDrops++; continue; }
        hostAddr = from;
        haveHostAddr = true;
        uint32_t id = getU32(buffer.data());
        uint16_t idx = getU16(buffer.data() + 4);
        uint16_t count = getU16(buffer.data() + 6);
        if (count == 0 || idx >= count) continue;

        if (!haveFrame || id != curId) {
            if (haveFrame && (int32_t)(id - curId) < 0) continue;  // stale chunk from an older frame
            if (haveFrame && curReceived < curCount) { dropped++; markLoss(); }  // previous frame never completed
            if (haveFrame && id - curId > 1) { missing += id - curId - 1; markLoss(); }  // whole frames lost
            haveFrame = true;
            curId = id; curCount = count; curReceived = 0;
            curCaptureUs = getU64(buffer.data() + 8);
            chunks.assign(count, {});
            got.assign(count, false);
        }
        if (count != curCount || got[idx]) continue;
        chunks[idx].assign(buffer.begin() + CHUNK_HEADER, buffer.begin() + n);
        got[idx] = true;
        if (++curReceived < curCount) { maybeRequestKeyframe(curId); continue; }

        // Frame complete: hand the whole H.264 packet to the decoder.
        size_t total = 0;
        for (auto& c : chunks) total += c.size();
        av_packet_unref(packet);
        if (av_new_packet(packet, (int)total) < 0) break;
        size_t off = 0;
        for (auto& c : chunks) { std::memcpy(packet->data + off, c.data(), c.size()); off += c.size(); }
        packet->pts = curCaptureUs ? (int64_t)curCaptureUs : AV_NOPTS_VALUE;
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
                maybeRequestKeyframe(curId);
                continue;
            }
            if (!startup) damaged++;  // decoded on a missing reference (old behaviour)
        }

        if (avcodec_send_packet(codecCtx, packet) != 0) continue;
        while (avcodec_receive_frame(codecCtx, frame) == 0) {
            decoded++;
            double latencyMs = -1;
            if (frame->pts != AV_NOPTS_VALUE && frame->pts > 0) {
                latencyMs = (av_gettime() - frame->pts) / 1000.0;
                latenciesMs.push_back(latencyMs);
            }
            if (decoded == 1 || decoded % 30 == 0) {
                double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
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
    }
    std::cout << "Client done: " << assembled << " frames reassembled, " << decoded
              << " decoded, " << dropped << " incomplete dropped, " << missing << " never arrived." << std::endl;
    if (opt.lossPct > 0)
        std::cout << "Simulated loss: dropped " << simulatedDrops << " of " << datagrams << " datagrams ("
                  << opt.lossPct << "% requested)" << std::endl;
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
        "               [--capture test|x11] [--display :0] [--no-recovery]\n"
        "  AetherClient --client [--port N] [--headless] [--frames N] [--snapshot out.ppm]\n"
        "               [--loss PCT] [--loss-seed N] [--no-recovery] [--idle-timeout S]\n"
        "\n"
        "The host captures frames (a test pattern, or the X11 screen with --capture x11;\n"
        "--display defaults to $DISPLAY), encodes them as H.264 and sends them over\n"
        "UDP to <client_ip>:<port>. The client listens on <port> (default 5000),\n"
        "reassembles, decodes, and shows them (if built with OpenCV) or logs them.\n"
        "After a lost frame the client freezes and asks the host for a keyframe;\n"
        "--no-recovery restores the old decode-through-loss behaviour. --loss PCT\n"
        "drops that share of received datagrams at random, to test this locally.\n";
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
            else if (a == "--no-recovery") opt.keyframeRequests = false;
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
