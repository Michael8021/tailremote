#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <tailrtc.h>

namespace tv::assist {

// What a media session of an assist run has beyond a Direct one: this computer's public address, the
// ways around a network that blocks it, and file transfers over the session's own connection.
// Only receive() may come from another thread than the rest, and it does not block.
struct SessionLink {
    virtual ~SessionLink() = default; // After tailrtc_destroy().
    // Before each offer is handled. Asks the network, so it takes up to seconds.
    virtual void prepare(tailrtc_t* rtc) = 0;
    // Turns the engine's answer to this offer into the one to send.
    virtual std::string complete(tailrtc_t* rtc, std::string answer, const std::string& offer) = 0;
    // From tailrtc's on_bulk_message.
    virtual void receive(const uint8_t* data, size_t size) = 0;
    // Before tailrtc_destroy(). Waits until nothing uses the engine any more.
    virtual void stop() = 0;
};
using OpenLink = std::function<std::unique_ptr<SessionLink>()>;

} // namespace tv::assist
