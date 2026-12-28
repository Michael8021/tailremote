#pragma once
#include "Desktop.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace tv {

// AMD's HEVC encoder through AMF, the driver's own interface. Media Foundation offers one QP floor
// and AMD applies it to key frames only, so a nearly still desktop costs tens of Mbps there.
class AmfHevc {
public:
    // Data is valid during the call only. Both run on the output thread.
    using Output = std::function<void(const uint8_t* data, size_t size, int64_t time, bool key)>;
    using Failure = std::function<void(const std::string& message)>;

    static bool available();

    AmfHevc();
    ~AmfHevc();
    AmfHevc(const AmfHevc&) = delete;

    bool open(ID3D11Device* device, int width, int height, int fps, int bitrate, bool hdr,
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
