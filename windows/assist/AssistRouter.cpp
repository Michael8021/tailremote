#include "AssistRouter.h"
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <random>

namespace tv::assist {
namespace {
constexpr unsigned kLeaseSeconds = 600;
constexpr int kPortTaken = 718;

std::string gatewayToward(const std::string& ip) {
    in_addr to{}, via{};
    MIB_IPFORWARDROW route{};
    if (inet_pton(AF_INET, ip.c_str(), &to) != 1 || GetBestRoute(to.s_addr, 0, &route) != NO_ERROR) return {};
    via.s_addr = route.dwForwardNextHop;
    char text[INET_ADDRSTRLEN]{};
    return via.s_addr != 0 && inet_ntop(AF_INET, &via, text, sizeof(text)) ? text : "";
}
} // namespace

std::shared_ptr<const RouterSearch> RouterSearch::start(std::string towardIp4) {
    auto search = std::make_shared<RouterSearch>();
    std::thread([search, to = std::move(towardIp4)] {
        const std::string gateway = gatewayToward(to);
        tr_router_t found{};
        if (!gateway.empty() && tr_router_find(gateway.c_str(), &found) == 0) search->router = found;
        search->finished = true;
    }).detach();
    return search;
}

RouterPort::RouterPort(std::shared_ptr<const RouterSearch> search, uint16_t enginePort, std::string publicIp, uint16_t publicPort)
    : search_(std::move(search)), enginePort_(enginePort), publicIp_(std::move(publicIp)), publicPort_(publicPort) {
    thread_ = std::thread([this] { run(); });
}

RouterPort::~RouterPort() {
    {
        std::lock_guard lock(mutex_);
        closing_ = true;
    }
    changed_.notify_all();
    thread_.join();
}

std::string RouterPort::candidate(int waitMs) {
    std::unique_lock lock(mutex_);
    changed_.wait_for(lock, std::chrono::milliseconds(waitMs), [this] { return decided_; });
    return candidate_;
}

bool RouterPort::pause(int ms) {
    std::unique_lock lock(mutex_);
    return !changed_.wait_for(lock, std::chrono::milliseconds(ms), [this] { return closing_; });
}

void RouterPort::run() {
    while (!search_->finished) if (!pause(50)) return;
    const auto& router = search_->router;
    uint16_t open = 0;
    // Behind a second NAT, the provider's, an open port on this router leads nowhere.
    if (router && publicIp_ == router->external_ip) {
        std::random_device random;
        // The first choice leaves the port that the viewer may already be trying as it is.
        const uint16_t choices[] = {publicPort_, enginePort_, static_cast<uint16_t>(49152 + random() % 16384),
                                    static_cast<uint16_t>(49152 + random() % 16384)};
        for (const uint16_t port : choices) {
            const int rc = tr_router_open_port(&*router, enginePort_, port, kLeaseSeconds);
            if (rc == 0) open = port;
            if (rc != kPortTaken) break;
        }
    }
    {
        std::lock_guard lock(mutex_);
        decided_ = true;
        if (open) {
            // Not "srflx": the viewer counts those to tell what kind of network this is.
            candidate_ = "a=candidate:96 1 udp 1694499071 " + publicIp_ + " " + std::to_string(open) +
                         " typ host generation 0\r\n";
        }
    }
    changed_.notify_all();
    if (!open) return;
    while (pause(kLeaseSeconds / 2 * 1000)) tr_router_open_port(&*router, enginePort_, open, kLeaseSeconds);
    tr_router_close_port(&*router, open);
}

} // namespace tv::assist
