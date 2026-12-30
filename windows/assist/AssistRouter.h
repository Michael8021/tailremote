#pragma once
#include "RouterPort.h"
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace tv::assist {

// Looks for a router that opens ports, on the way to an address, while the viewer's page loads.
// Nobody waits for it to end, or a silent router would hold up closing the app.
struct RouterSearch {
    static std::shared_ptr<const RouterSearch> start(std::string towardIp4);
    std::atomic_bool finished{false};
    std::optional<tr_router_t> router; // Valid once finished.
};

// One port on the router that leads to the engine's. Removed with this object, and by the router
// itself soon after a crash.
class RouterPort {
public:
    RouterPort(std::shared_ptr<const RouterSearch> search, uint16_t enginePort, std::string publicIp, uint16_t publicPort);
    ~RouterPort();
    // The SDP line for it, or nothing. The router may take a moment to answer.
    std::string candidate(int waitMs);

private:
    void run();
    bool pause(int ms); // False when closing.

    const std::shared_ptr<const RouterSearch> search_;
    const uint16_t enginePort_;
    const std::string publicIp_;
    const uint16_t publicPort_;
    std::mutex mutex_;
    std::condition_variable changed_;
    bool closing_ = false;
    bool decided_ = false;
    std::string candidate_;
    std::thread thread_;
};

} // namespace tv::assist
