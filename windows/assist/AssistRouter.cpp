#include "AssistPlatform.h"
#include "AssistRouter.h"
#ifdef _WIN32
#include <iphlpapi.h>
#else
#include <net/route.h>
#include <sys/time.h>
#endif
#include <cstring>
#include <random>

namespace tv::assist {
namespace {
constexpr unsigned kLeaseSeconds = 600;
constexpr int kPortTaken = 718;

#ifndef _WIN32
in_addr nextHop(in_addr to) {
    struct { rt_msghdr head; char addresses[512]; } message{};
    in_addr via{};
    const int s = ::socket(PF_ROUTE, SOCK_RAW, AF_INET);
    if (s < 0) return via;
    const timeval timeout{1, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    sockaddr_in destination{};
    destination.sin_len = sizeof(destination);
    destination.sin_family = AF_INET;
    destination.sin_addr = to;
    std::memcpy(message.addresses, &destination, sizeof(destination));
    message.head.rtm_msglen = sizeof(message.head) + sizeof(destination);
    message.head.rtm_version = RTM_VERSION;
    message.head.rtm_type = RTM_GET;
    message.head.rtm_addrs = RTA_DST;
    message.head.rtm_seq = 1;
    const pid_t self = getpid();
    ssize_t n = ::write(s, &message, message.head.rtm_msglen);
    // Every program's questions and answers pass here.
    for (int left = 64; n > 0 && left > 0; --left) {
        n = ::read(s, &message, sizeof(message));
        if (n < static_cast<ssize_t>(sizeof(message.head)) || message.head.rtm_type != RTM_GET ||
            message.head.rtm_pid != self || message.head.rtm_seq != 1) continue;
        if (message.head.rtm_errno || !(message.head.rtm_flags & RTF_GATEWAY)) break;
        const char* at = message.addresses;
        const char* end = reinterpret_cast<const char*>(&message) + n;
        for (int bit = 1; bit <= RTA_GATEWAY && at < end; bit <<= 1) {
            if (!(message.head.rtm_addrs & bit)) continue;
            const auto* address = reinterpret_cast<const sockaddr*>(at);
            if (bit == RTA_GATEWAY && address->sa_family == AF_INET && at + sizeof(sockaddr_in) <= end) {
                via = reinterpret_cast<const sockaddr_in*>(at)->sin_addr;
            }
            at += address->sa_len ? (address->sa_len + 3) & ~3 : 4;
        }
        break;
    }
    ::close(s);
    return via;
}
#endif

std::string gatewayToward(const std::string& ip) {
    in_addr to{}, via{};
    if (inet_pton(AF_INET, ip.c_str(), &to) != 1) return {};
#ifdef _WIN32
    MIB_IPFORWARDROW route{};
    if (GetBestRoute(to.s_addr, 0, &route) != NO_ERROR) return {};
    via.s_addr = route.dwForwardNextHop;
#else
    via = nextHop(to);
#endif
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
