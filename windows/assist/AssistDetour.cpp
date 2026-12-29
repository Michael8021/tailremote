#include "AssistDetour.h"
#include "Json.h"
#include <windows.h>
#include <ws2tcpip.h>

namespace tv::assist {

Detour::Detour(uint16_t enginePort) : enginePort_(enginePort) {
    for (auto& s : peers_) s = INVALID_SOCKET;
}

std::shared_ptr<Detour> Detour::open(const Endpoint& endpoint, const std::string& key, uint16_t enginePort) {
    std::shared_ptr<Detour> out(new Detour(enginePort));
    auto hello = MutJsonDoc::object();
    hello.root().set("type", "media").set("key", key);
    const std::string text = hello.dump();
    std::string reply;
    if (!out->socket_.open(endpoint) || !out->socket_.send(text.data(), text.size(), true) ||
        out->socket_.receive(reply) != RelaySocket::Message::Text) {
        return nullptr;
    }
    const auto doc = JsonDoc::parse(reply);
    const std::string address = doc.root().str("address");
    const int port = doc.root().i32("port");
    in_addr parsed{};
    if (inet_pton(AF_INET, address.c_str(), &parsed) != 1 || port <= 0 || port > 65535) return nullptr;
    // The lowest priority there is: anything else that works is better.
    out->candidate_ = "a=candidate:97 1 udp 16777215 " + address + " " + std::to_string(port) +
                      " typ relay raddr 0.0.0.0 rport 0\r\n";
    out->toEngine_ = std::thread([d = out.get()] { d->toEngine(); });
    out->fromEngine_ = std::thread([d = out.get()] { d->fromEngine(); });
    return out;
}

Detour::~Detour() {
    closing_ = true;
    socket_.close();
    if (toEngine_.joinable()) toEngine_.join();
    if (fromEngine_.joinable()) fromEngine_.join();
    for (auto& s : peers_) if (s != INVALID_SOCKET) closesocket(s);
}

SOCKET Detour::peer(uint8_t number) {
    if (number >= kMaxPeers) return INVALID_SOCKET;
    SOCKET s = peers_[number];
    if (s != INVALID_SOCKET) return s;
    s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return s;
    sockaddr_in engine{};
    engine.sin_family = AF_INET;
    engine.sin_port = htons(enginePort_);
    engine.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    u_long nonBlocking = 1;
    // Room for a key frame, but not for seconds of video when the link is slower than that.
    const int buffer = 512 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buffer), sizeof(buffer));
    if (ioctlsocket(s, FIONBIO, &nonBlocking) != 0 ||
        ::connect(s, reinterpret_cast<sockaddr*>(&engine), sizeof(engine)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    peers_[number] = s;
    return s;
}

void Detour::toEngine() {
    static constexpr std::string_view kPong = "{\"type\":\"pong\"}";
    std::string message;
    for (;;) {
        const auto kind = socket_.receive(message);
        if (kind == RelaySocket::Message::None) break;
        if (kind == RelaySocket::Message::Text) {
            socket_.send(kPong.data(), kPong.size(), true); // Only pings come here.
            continue;
        }
        if (message.size() < 2) continue;
        const SOCKET s = peer(static_cast<uint8_t>(message[0]));
        if (s != INVALID_SOCKET) ::send(s, message.data() + 1, static_cast<int>(message.size() - 1), 0);
    }
    closing_ = true;
}

void Detour::fromEngine() {
    std::array<char, 1 + kMaxDatagram> packet;
    while (!closing_) {
        WSAPOLLFD polled[kMaxPeers];
        uint8_t numbers[kMaxPeers];
        ULONG count = 0;
        for (uint8_t i = 0; i < kMaxPeers; ++i) {
            const SOCKET s = peers_[i];
            if (s == INVALID_SOCKET) continue;
            polled[count] = {s, POLLRDNORM, 0};
            numbers[count++] = i;
        }
        // The timeout is also how soon a new peer is noticed.
        if (count == 0) {
            Sleep(20);
            continue;
        }
        if (WSAPoll(polled, count, 20) <= 0) continue;
        for (ULONG i = 0; i < count; ++i) {
            if (polled[i].revents == 0) continue;
            packet[0] = static_cast<char>(numbers[i]);
            // In turns, so that one peer cannot hold up another.
            for (int left = 32; left > 0; --left) {
                const int n = recv(polled[i].fd, packet.data() + 1, kMaxDatagram, 0);
                if (n <= 0) break;
                // Blocks while the link is full; the loopback socket then drops what does not fit.
                if (!socket_.send(packet.data(), static_cast<size_t>(n) + 1, false)) return;
            }
        }
    }
}

} // namespace tv::assist
