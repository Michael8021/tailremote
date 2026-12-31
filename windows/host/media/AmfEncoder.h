#pragma once
#include "Desktop.h"
#include "EncoderSelection.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace tv {

// AMD's encoders through AMF, the driver's own interface. Media Foundation gives no say in two things
// that decide the picture. The preset: only "quality" follows text that moves. With "balanced" a
// scrolled page costs twice the data and comes out unreadable, at the same speed. And for HEVC the QP
// floor, which AMD applies to key frames only there, so a nearly still desktop costs tens of Mbps.
// Do not call setBitrate() often: every change starts the rate control over (see SteadyRate.h).
class AmfEncoder {
public:
    // Data is valid during the call only. Both run on the output thread.
    using Output = std::function<void(const uint8_t* data, size_t size, int64_t time, bool key)>;
    using Failure = std::function<void(const std::string& message)>;

    static bool available();

    AmfEncoder();
    ~AmfEncoder();
    AmfEncoder(const AmfEncoder&) = delete;

    bool open(ID3D11Device* device, int width, int height, int fps, int bitrate, bool hevc, H264Profile profile, bool hdr,
              Output output, Failure failure, std::string* err);
    // The texture to draw the next frame into, before submit().
    ID3D11Texture2D* input(std::string* err);
    bool submit(int64_t time, int64_t duration, bool key, std::string* err);
    void setBitrate(int bitrate);

private:
    struct State;
    std::unique_ptr<State> s_;
};

} // namespace tv
