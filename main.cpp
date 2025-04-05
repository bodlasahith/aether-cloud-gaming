#include <iostream>
#include <thread>
#include <chrono>
#include <vector>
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
    #include <opencv2/opencv.hpp>
    #include <unistd.h>
#endif

// Windows Desktop Duplication API includes
#ifdef _WIN32
    #include <d3d11.h>
    #include <dxgi1_2.h>
    #include <windows.h>
    #pragma comment(lib, "d3d11.lib")
    #pragma comment(lib, "dxgi.lib")
#endif

// Destination for UDP streaming
const char* DEST_IP = "141.142.253.43";
const int DEST_PORT = 5000;
const int BUFFER_SIZE = 65536; // Buffer size for UDP packets

// Initialize a UDP socket and destination address.
int initUDPSocket(struct sockaddr_in &destAddr) {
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
    destAddr.sin_family = AF_INET;
    destAddr.sin_port = htons(DEST_PORT);
    destAddr.sin_addr.s_addr = inet_addr(DEST_IP);
    return sock;
}

// Initialize an FFmpeg H.264 encoder.
AVCodecContext* initEncoder(int width, int height, int fps) {
    // avcodec_register_all();
    const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_H264);
    if (!codec) {
         std::cerr << "H264 codec not found" << std::endl;
         return nullptr;
    }
    AVCodecContext *c = avcodec_alloc_context3(codec);
    if (!c) {
         std::cerr << "Could not allocate video codec context" << std::endl;
         return nullptr;
    }
    c->bit_rate = 400000;
    c->width = width;
    c->height = height;
    c->time_base = (AVRational){1, fps};
    c->framerate = (AVRational){fps, 1};
    c->gop_size = 10;
    c->max_b_frames = 1;
    c->pix_fmt = AV_PIX_FMT_YUV420P;
    if (avcodec_open2(c, codec, NULL) < 0) {
         std::cerr << "Could not open codec" << std::endl;
         avcodec_free_context(&c);
         return nullptr;
    }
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
// Linux (or fallback) dummy capture implementation.
AVFrame* captureFrame(int width, int height) {
    AVFrame* frame = av_frame_alloc();
    if (!frame) return nullptr;
    frame->format = AV_PIX_FMT_YUV420P;
    frame->width = width;
    frame->height = height;
    if (av_frame_get_buffer(frame, 32) < 0) {
         av_frame_free(&frame);
         return nullptr;
    }
    for (int y = 0; y < height; y++) {
         memset(frame->data[0] + y * frame->linesize[0], 128, width);
    }
    for (int y = 0; y < height/2; y++) {
         memset(frame->data[1] + y * frame->linesize[1], 64, width/2);
         memset(frame->data[2] + y * frame->linesize[2], 64, width/2);
    }
    return frame;
}
#endif

// Encode the captured frame and send it over UDP.
bool encodeAndSendFrame(AVFrame* frame, AVCodecContext* enc_ctx, int sock, struct sockaddr_in &destAddr) {
    if (avcodec_send_frame(enc_ctx, frame) < 0) {
         std::cerr << "Error sending frame for encoding" << std::endl;
         return false;
    }
    AVPacket pkt;
    av_init_packet(&pkt);
    pkt.data = NULL;
    pkt.size = 0;
    int ret = avcodec_receive_packet(enc_ctx, &pkt);
    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
         return false;
    } else if (ret < 0) {
         std::cerr << "Error during encoding" << std::endl;
         return false;
    }
    // Send the encoded packet via UDP.
    int sent = sendto(sock, (const char*)pkt.data, pkt.size, 0, (struct sockaddr*)&destAddr, sizeof(destAddr));
    if (sent < 0) {
         std::cerr << "Failed to send packet over UDP" << std::endl;
         av_packet_unref(&pkt);
         return false;
    }
    std::cout << "Encoded frame sent, packet size: " << pkt.size << " bytes." << std::endl;
    av_packet_unref(&pkt);
    return true;
}

void runHost() {
    std::cout << "Starting Aether Streaming Module with Capture, Encoding, and UDP Streaming..." << std::endl;
    
    // Pause briefly to allow resource monitoring baselines to initialize.
    std::this_thread::sleep_for(std::chrono::seconds(1));
    
    // Streaming and encoding settings.
    int width = 1920, height = 1080, fps = 30;
    AVCodecContext* encoder = initEncoder(width, height, fps);
    if (!encoder) {
        std::cerr << "Failed to initialize encoder" << std::endl;
        return;
    }
    
    // Initialize UDP socket.
    struct sockaddr_in destAddr;
    int sock = initUDPSocket(destAddr);
    if (sock < 0) {
        avcodec_free_context(&encoder);
        std::cerr << "Failed to initialize UDP socket" << std::endl;
        return;
    }
    
    // Main loop: capture, encode, stream, and display resource status.
    while (true) {
        ResourceStatus status = getResourceStatus();
        std::cout << "Resource Status - CPU: " << status.cpuUsage << "%, "
                << "Memory: " << status.memoryUsage << "%, "
                << "GPU: " << status.gpuUsage << "%, "
                << "Storage: " << status.storageUsage << "%" << std::endl;
        
        // Capture a frame using the platform-specific implementation.
        AVFrame* frame = captureFrame(width, height);
        if (!frame) {
            std::cerr << "Failed to capture frame" << std::endl;
            continue;
        }
        
        // Optionally: if your encoder requires YUV420P and the captured frame is BGRA,
        // use FFmpeg's swscale API here to convert the frame format.
        // For simplicity, this example assumes the encoder accepts the input.
        
        // Encode and stream the captured frame via UDP.
        encodeAndSendFrame(frame, encoder, sock, destAddr);
        
        // Free the frame after processing.
        av_frame_free(&frame);
        
        // Sleep to maintain the desired frame rate.
        std::this_thread::sleep_for(std::chrono::milliseconds(1000 / fps));
    }
    
    // Cleanup (unreachable in this infinite loop; add signal handling as needed).
    avcodec_free_context(&encoder);

    #ifdef _WIN32
        closesocket(sock);
        WSACleanup();
    #else
        close(sock);
    #endif
}

void runClient(std::string hostIp) {
    std::cout << "Starting Aether Client, connecting to " << hostIp << "..." << std::endl;

    // avcodec_register_all();

    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec) {
        std::cerr << "H.264 codec not found!" << std::endl;
        return;
    }

    AVCodecContext* codecCtx = avcodec_alloc_context3(codec);
    if (!codecCtx) {
        std::cerr << "Could not allocate codec context!" << std::endl;
        return;
    }

    if (avcodec_open2(codecCtx, codec, nullptr) < 0) {
        std::cerr << "Could not open codec!" << std::endl;
        return;
    }

    std::cout << "Codec opened successfully!" << std::endl;
    std::cout << "Starting UDP receiver..." << std::endl;

    AVPacket* packet = av_packet_alloc();
    std::cout << "Packet allocated!" << std::endl;
    AVFrame* frame = av_frame_alloc();
    std::cout << "Frame allocated!" << std::endl;
    AVFrame* rgbFrame = av_frame_alloc();
    std::cout << "RGB Frame allocated!" << std::endl;

    struct SwsContext* swsCtx = nullptr;
    uint8_t* rgbBuffer = nullptr;

    std::cout << "Setting up OpenCV window..." << std::endl;
    // UDP Socket setup
    int sockfd = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in servaddr {};
    servaddr.sin_family = AF_INET;
    servaddr.sin_port = htons(DEST_PORT);
    servaddr.sin_addr.s_addr = INADDR_ANY;

    // Bind the socket to the address and port
    std::cout << "Binding socket to address and port..." << std::endl;

    if (bind(sockfd, (struct sockaddr*)&servaddr, sizeof(servaddr)) < 0) {
        std::cout << "Bind failed!" << std::endl;
        perror("bind failed");
        return;
    }

    std::cout << "Receiver is listening on port " << DEST_PORT << "...\n";

    uint8_t buffer[BUFFER_SIZE];

    while (true) {
        ssize_t bytes_received = recv(sockfd, buffer, sizeof(buffer), 0);
        if (bytes_received < 0) {
            perror("recv failed");
            break;
        }

        av_packet_unref(packet);
        av_new_packet(packet, bytes_received);
        memcpy(packet->data, buffer, bytes_received);

        if (avcodec_send_packet(codecCtx, packet) == 0) {
            while (avcodec_receive_frame(codecCtx, frame) == 0) {
                if (!swsCtx) {
                    swsCtx = sws_getContext(
                        frame->width, frame->height, (AVPixelFormat)frame->format,
                        frame->width, frame->height, AV_PIX_FMT_BGR24,
                        SWS_BILINEAR, nullptr, nullptr, nullptr
                    );

                    int numBytes = av_image_get_buffer_size(AV_PIX_FMT_BGR24, frame->width, frame->height, 1);
                    rgbBuffer = (uint8_t*)av_malloc(numBytes * sizeof(uint8_t));
                    av_image_fill_arrays(rgbFrame->data, rgbFrame->linesize, rgbBuffer, AV_PIX_FMT_BGR24,
                                         frame->width, frame->height, 1);
                }

                sws_scale(swsCtx, frame->data, frame->linesize, 0, frame->height,
                          rgbFrame->data, rgbFrame->linesize);

                cv::Mat img(frame->height, frame->width, CV_8UC3, rgbFrame->data[0], rgbFrame->linesize[0]);
                cv::imshow("Aether Client Stream", img);
                if (cv::waitKey(1) == 27) break; // ESC key to stop
            }
        }
    }

    av_packet_free(&packet);
    av_frame_free(&frame);
    av_frame_free(&rgbFrame);
    avcodec_free_context(&codecCtx);
    if (rgbBuffer) av_free(rgbBuffer);
    if (swsCtx) sws_freeContext(swsCtx);
    close(sockfd);
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cerr << "Usage: ./AetherClient --host OR ./AetherClient --client <host_ip>\n";
        return 1;
    }

    std::string mode = argv[1];

    if (mode == "--host") {
        runHost();
    } else if (mode == "--client") {
        if (argc < 3) {
            std::cerr << "Usage: ./AetherClient --client <host_ip>\n";
            return 1;
        }
        std::string hostIp = argv[2];
        runClient(hostIp);
    } else {
        std::cerr << "Invalid argument. Use --host or --client <host_ip>" << std::endl;
        return 1;
    }

    return 0;
}
