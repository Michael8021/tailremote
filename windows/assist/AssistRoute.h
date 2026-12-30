#pragma once
#include "AssistRouter.h"
#include "AssistSocket.h"
#include "SessionLink.h"
#include <atomic>
#include <memory>
#include <string>

namespace tv::assist {

// How one assist run reaches the relay and what the relay may reach here. Shared by its sessions.
struct Route {
    // Resolves the relay's name and starts to look for a router that opens ports.
    static std::shared_ptr<Route> open(Endpoint server, std::string key, std::string token);

    Endpoint server;
    std::string key;    // Names the run to the relay.
    std::string token;  // Lets requests into this run's host.
    std::string stunIp;
    std::shared_ptr<const RouterSearch> router;
    std::atomic<uint16_t> hostPort{0};
};

std::unique_ptr<SessionLink> openLink(std::shared_ptr<const Route> route);

} // namespace tv::assist
