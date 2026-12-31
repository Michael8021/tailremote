#include "AssistPlatform.h"
#include "AssistRoute.h"
#include "AssistDetour.h"
#include "AssistFiles.h"
#include <chrono>
#include <mutex>
#include <thread>
#include <utility>

namespace tv::assist {
namespace {
constexpr uint16_t kStunPort = 3478;
constexpr uint16_t kStunAltPort = 30140;

class Link final : public SessionLink {
public:
    explicit Link(std::shared_ptr<const Route> route)
        : route_(std::move(route)),
          files_(route_->hostPort, route_->token, [this](const std::string& message) { return sendFile(message); }) {}

    void prepare(tailrtc_t* rtc) override {
        const bool first = rtc_.exchange(rtc) == nullptr;
        // Later on the network may have changed, or not have answered the first time.
        if (!findPublicAddress(rtc, first ? 1500 : 1000) && first) {
            detour_ = Detour::open(route_->server, route_->key, tailrtc_local_port(rtc));
        }
    }

    std::string complete(tailrtc_t* rtc, std::string answer, const std::string& offer) override {
        const auto at = answer.find("a=end-of-candidates");
        if (at != std::string::npos) {
            answer.insert(at, publicCandidates_ + (publicPort_ ? publicPort_->candidate(300) : std::string()) +
                                  (detour_ ? detour_->candidate() : std::string()));
        }
        // For a viewer whose network changes ports: it says which ones it may come from.
        tailrtc_open_toward(rtc, offer.c_str());
        return answer;
    }

    void receive(const uint8_t* data, size_t size) override { files_.receive(data, size); }

    void stop() override {
        stopped_ = true;
        files_.stop();
    }

private:
    // Keeps what is known when the server does not answer.
    bool findPublicAddress(tailrtc_t* rtc, int timeoutMs) {
        tailrtc_public_addr_t found{};
        if (route_->stunIp.empty() ||
            tailrtc_gather_srflx(rtc, route_->stunIp.c_str(), kStunPort, kStunAltPort, timeoutMs, &found) != 0) {
            return false;
        }
        const auto line = [&](const char* start, uint16_t port) {
            return start + std::string(found.ip) + " " + std::to_string(port) + " typ srflx raddr 0.0.0.0 rport 0\r\n";
        };
        publicCandidates_ = line("a=candidate:99 1 udp 1694498815 ", found.port);
        char probe[64];
        if (tailrtc_probe_line(rtc, probe, sizeof(probe)) == 0) publicCandidates_ += probe;
        if (!publicPort_) {
            publicPort_ = std::make_unique<RouterPort>(route_->router, tailrtc_local_port(rtc), found.ip, found.port);
        }
        // Two ports tell the viewer that this network gives every destination another one.
        if (found.alt_port != found.port) publicCandidates_ += line("a=candidate:98 1 udp 1694498559 ", found.alt_port);
        return true;
    }

    bool sendFile(const std::string& message) {
        while (!stopped_) {
            const int rc = tailrtc_send_bulk(rtc_, reinterpret_cast<const uint8_t*>(message.data()), message.size());
            if (rc != -3) return rc == 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return false;
    }

    const std::shared_ptr<const Route> route_;
    std::atomic<tailrtc_t*> rtc_{nullptr};
    std::atomic_bool stopped_{false};
    std::string publicCandidates_; // SDP lines with this side's public address, for every answer.
    std::shared_ptr<Detour> detour_;
    std::unique_ptr<RouterPort> publicPort_;
    Files files_;
};
} // namespace

std::shared_ptr<Route> Route::open(Endpoint server, std::string key, std::string token) {
    auto route = std::make_shared<Route>();
    route->stunIp = resolveIPv4(server.host);
    route->router = RouterSearch::start(route->stunIp);
    route->server = std::move(server);
    route->key = std::move(key);
    route->token = std::move(token);
    return route;
}

std::unique_ptr<SessionLink> openLink(std::shared_ptr<const Route> route) {
    return std::make_unique<Link>(std::move(route));
}

} // namespace tv::assist
