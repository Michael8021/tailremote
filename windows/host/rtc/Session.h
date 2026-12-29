#pragma once
#include "media/CapturePolicy.h"
#include "Input.h"
#include "focus/TextFocusProbe.h"
#include "Loopback.h"
#include "RtcMedia.h"
#include <tailrtc.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace tv {
struct Rtc {
    Rtc();
    ~Rtc();
    Rtc(const Rtc&) = delete;
    Rtc& operator=(const Rtc&) = delete;
    void startHevcProbe();
    bool hevcSupported() const { return hevc_.load(std::memory_order_acquire); }
    bool ensureHevcSupported();
    // Set before any session exists; makes answers carry the public address as well.
    // detour() is for a network where the server does not answer over UDP: it finds another way for
    // the engine's port, open while the result lives, and gives the SDP line for it.
    using Detour = std::function<std::shared_ptr<void>(uint16_t enginePort, std::string& candidate)>;
    // openPort() asks the router to let the engine's port in. The answer may take a moment.
    struct PublicPort {
        virtual ~PublicPort() = default;
        virtual std::string candidate(int waitMs) = 0; // The SDP line for it, or nothing.
    };
    using OpenPort = std::function<std::unique_ptr<PublicPort>(uint16_t enginePort, const std::string& publicIp, uint16_t publicPort)>;
    // Files over the session's own connection. The link gets what the viewer sends, on a thread that
    // must not wait, and answers with send(), which waits for room and fails once the session ends.
    struct FileLink {
        virtual ~FileLink() = default;
        virtual void receive(const uint8_t* data, size_t size) = 0;
        virtual void stop() = 0; // After this nothing calls send() any more.
    };
    using SendFile = std::function<bool(const std::string& message)>;
    using OpenFiles = std::function<std::unique_ptr<FileLink>(SendFile send)>;
    void setFiles(OpenFiles openFiles) { openFiles_ = std::move(openFiles); }
    bool hasFiles() const { return static_cast<bool>(openFiles_); }
    void setStunServer(std::string ip, uint16_t port, uint16_t altPort, Detour detour, OpenPort openPort) {
        stunIp_ = std::move(ip);
        stunPort_ = port;
        stunAltPort_ = altPort;
        detour_ = std::move(detour);
        openPort_ = std::move(openPort);
    }
private:
    friend class Session;
    std::string stunIp_;
    uint16_t stunPort_ = 0, stunAltPort_ = 0;
    Detour detour_;
    OpenPort openPort_;
    OpenFiles openFiles_;
    std::atomic_bool hevc_{false};
    std::atomic_bool probeStarted_{false};
    std::thread probeThread_;
};

struct SessionDiag {
    std::string connectionState;
    std::string iceState;
    std::string encoder;
    std::string capture;
    std::string colorConvert;
    std::string error;
    std::string errorCode;
    int width = 0;
    int height = 0;
    int fps = 0;
    int framesEncoded = 0;
    bool hdr = false;
    uint64_t connectedAtMs = 0;
};

class Session {
public:
    Session(Rtc&, Display, int fps, int maxBitrate, bool showCursor = false,
            Input::InputSink inputSink = nullptr, void* inputSinkCtx = nullptr);
    ~Session();
    bool valid() const { return transport_ != nullptr; }

    bool updateStream(std::optional<int> fps, std::optional<int> maxBitrate,
                      std::optional<bool> showCursor = std::nullopt, std::string* err = nullptr,
                      std::optional<PixelSize> maxSize = std::nullopt);
    bool switchDisplay(Display display, std::optional<int> fps, std::optional<int> maxBitrate,
                       std::optional<bool> showCursor = std::nullopt,
                       std::optional<std::string> expectedDisplayId = std::nullopt);
    std::string currentDisplayId() const;
    bool answer(const std::string& offer, const std::vector<std::string>& hostIps, bool audio,
                std::string& sdpOut, std::string& errOut,
                const std::string& codec = "", const std::string& preferredCodec = "",
                bool direct = false, int hevcLevel = 0, int maxWidth = 0, int maxHeight = 0,
                bool hdr = false);
    std::shared_ptr<StreamStats> stats = std::make_shared<StreamStats>();
    SessionDiag diagnostics() const;
    bool expired() const;
    void displayChanged();
    void sendMessage(const std::string& text);
    void sendBinary(const uint8_t* data, size_t len);
    void sendBinary(const std::vector<uint8_t>& data);

private:
    friend struct SessionBitrateTestAccess;
    static void onConnectedCb(void* ud);
    static void onDisconnectedCb(void* ud);
    static void onRequestKeyframeCb(void* ud);
    static void onTargetBitrateCb(void* ud, uint32_t bps);
    static void onDataChannelOpenCb(void* ud, const char* label);
    static void onDataChannelMessageCb(void* ud, const uint8_t* data, size_t len);
    static void onBulkMessageCb(void* ud, const uint8_t* data, size_t len);

    void closeSession();
    bool sendFile(const std::string& message);
    void configureStream(int fps, int maxBitrate);
    void startVideoLocked(VideoCodec codec, H264Profile h264Profile, CaptureFitPolicy fitPolicy, bool hdr = false);
    void syncAudioLocked(bool wantAudio);

    Rtc& rtc_;
    Display display_;
    Input input_;
    std::unique_ptr<TextFocusProbe> textFocus_;
    tailrtc_t* transport_ = nullptr;
    tailrtc_video_codec_t negotiatedCodec_ = TAILRTC_CODEC_H264;
    CaptureFitPolicy fitPolicy_{};
    std::unique_ptr<VideoPipeline> video_;
    Loopback loopback_;

    int fps_, maxBitrate_, startBitrate_;
    std::atomic_bool offered_{false};
    bool rateConfigured_ = false;
    bool findPublicAddress(int timeoutMs);
    std::string publicCandidates_; // SDP lines with this side's public address, for every answer.
    std::string detourCandidate_;
    std::shared_ptr<void> detour_;
    std::unique_ptr<Rtc::PublicPort> publicPort_;
    std::unique_ptr<Rtc::FileLink> files_;
    std::chrono::steady_clock::time_point created_ = std::chrono::steady_clock::now();
    std::atomic_bool connected_{false};
    std::atomic_bool closed_{false};
    std::atomic_bool dcOpen_{false};
    std::atomic<uint64_t> connectedAtMs_{0};
    std::atomic<uint64_t> lastKeyframeReqMs_{0};
    std::atomic<uint64_t> lastSasReqMs_{0};
    std::atomic<uint64_t> peerEventCount_{0};
    bool timerPeriodActive_ = false;
    int maxBitrateLimit_ = 25000000;
    int lastTargetBitrate_ = 4000000;
    bool hasTransportTarget_ = false;
    mutable std::mutex negotiation_;
    std::mutex videoMutex_;
    mutable std::mutex displayIdMutex_;
    mutable std::mutex livenessMutex_;
    mutable ActiveStreamLivenessState liveness_;
    std::string displayId_;
};
} // namespace tv
