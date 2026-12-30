#pragma once
#include "AssistPlatform.h"
#include "AssistSocket.h"
#include <array>
#include <atomic>
#include <memory>
#include <string>
#include <thread>

namespace tv::assist {

// Media for a network that blocks UDP: datagrams travel to the relay over a WebSocket, and the
// relay gives them a UDP port of its own. Here every peer behind that port is a loopback socket,
// so the engine needs to know nothing about it. Framing: assist/relay/detour.go.
class Detour {
public:
    // Blocks while connecting. Returns null when the relay cannot be reached or refuses.
    static std::shared_ptr<Detour> open(const Endpoint& endpoint, const std::string& key, uint16_t enginePort);
    ~Detour();
    // The SDP line that sends the viewer to the relay's port.
    const std::string& candidate() const { return candidate_; }

private:
    static constexpr size_t kMaxPeers = 8;
    static constexpr int kMaxDatagram = 2048;

    explicit Detour(uint16_t enginePort);
    void toEngine();
    void fromEngine();
    SOCKET peer(uint8_t number);

    RelaySocket socket_;
    const uint16_t enginePort_;
    std::string candidate_;
    std::array<std::atomic<SOCKET>, kMaxPeers> peers_; // Added by toEngine() only, closed at the end.
    std::atomic_bool closing_{false};
    std::thread toEngine_;
    std::thread fromEngine_;
};

} // namespace tv::assist
