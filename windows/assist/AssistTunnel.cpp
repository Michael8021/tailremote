#include "AssistPlatform.h"
#include "AssistTunnel.h"
#include "Json.h"
#include <utility>

namespace tv::assist {
namespace {
constexpr uint64_t kResumeMs = 55000;  // The relay keeps a lost session for 60 s.
} // namespace

std::optional<Endpoint> parseEndpoint(std::string_view url) {
    Endpoint out;
    if (url.starts_with("https://")) url.remove_prefix(8);
    else if (url.starts_with("http://")) {
        url.remove_prefix(7);
        out.secure = false;
        out.port = 80;
    }
    if (url.empty()) return std::nullopt;
    const auto colon = url.find(':');
    out.host = url.substr(0, colon);
    if (colon != std::string_view::npos) {
        out.port = static_cast<uint16_t>(std::strtoul(std::string(url.substr(colon + 1)).c_str(), nullptr, 10));
    }
    return out;
}

Tunnel::Tunnel(Endpoint endpoint, std::string name, Handler handler)
    : endpoint_(std::move(endpoint)), name_(std::move(name)), handler_(std::move(handler)),
      bridge_([this](const std::string& frame) { return send(frame, false); }, 32 * 1024) {
    thread_ = std::thread([this] { run(); });
    watcher_ = std::thread([this] { watch(); });
}

Tunnel::~Tunnel() {
    stopAt_ = nowMs();
    stopping_ = true;
    {
        // Taking the lock pairs the flag with changed_ waits.
        std::lock_guard lock(mutex_);
    }
    changed_.notify_all();
    // The relay answers "end", which finishes receive(); watch() forces it otherwise.
    send("{\"type\":\"end\"}", true);
    thread_.join();
    finished_ = true;
    changed_.notify_all();
    watcher_.join();
}

void Tunnel::allow(uint16_t port, const std::string& token) {
    bridge_.setPort(port);
    auto doc = MutJsonDoc::object();
    doc.root().set("type", "allow").set("token", token);
    send(doc.dump(), true);
}

bool Tunnel::sleepUnlessStopping(int ms) {
    std::unique_lock lock(mutex_);
    changed_.wait_for(lock, std::chrono::milliseconds(ms), [this] { return stopping_.load(); });
    return !stopping_;
}

void Tunnel::run() {
    uint64_t lostAt = 0;
    while (!stopping_) {
        if (connect()) {
            lostAt = 0;
            const bool ended = receive();
            closeSocket();
            bridge_.closeStreams();
            if (stopping_) return;
            if (ended) return handler_(Event::End, {});
        } else {
            closeSocket();
        }
        if (stopping_) return;
        // Only an allowed session can be resumed; the media itself keeps flowing meanwhile.
        const uint64_t now = nowMs();
        if (lostAt == 0) lostAt = now;
        if (bridge_.port() == 0 || now - lostAt > kResumeMs) return handler_(Event::Lost, {});
        if (!sleepUnlessStopping(2000)) return;
    }
}

void Tunnel::watch() {
    while (!finished_) {
        {
            std::unique_lock lock(mutex_);
            changed_.wait_for(lock, std::chrono::milliseconds(500));
        }
        const uint64_t now = nowMs();
        const uint64_t last = lastReceived_;
        if ((last != 0 && now > last && now - last > RelaySocket::kSilenceMs) ||
            (stopping_ && now - stopAt_ > 1500)) {
            closeSocket();
        }
    }
}

bool Tunnel::connect() {
    lastReceived_ = 0;
    if (!socket_.open(endpoint_)) return false;
    auto hello = MutJsonDoc::object();
    hello.root().set("type", "hello").set("name", name_);
    if (bridge_.port() != 0) hello.root().set("key", key());
    lastReceived_ = nowMs();
    return send(hello.dump(), true);
}

std::string Tunnel::key() {
    std::lock_guard lock(mutex_);
    return key_;
}

void Tunnel::closeSocket() {
    lastReceived_ = 0;
    socket_.close();
}

bool Tunnel::receive() {
    std::string message;
    for (;;) {
        const auto kind = socket_.receive(message);
        if (kind == RelaySocket::Message::None) return false;
        lastReceived_ = nowMs();
        if (kind == RelaySocket::Message::Text) {
            bool ended = false;
            if (!onText(message, ended)) return ended;
        } else if (!bridge_.handle(message)) {
            return false;
        }
    }
}

bool Tunnel::onText(const std::string& text, bool& ended) {
    const auto doc = JsonDoc::parse(text);
    const std::string type = doc.root().str("type");
    if (type == "ping") return send("{\"type\":\"pong\"}", true);
    if (type == "end") {
        ended = true;
        return false;
    }
    if (stopping_) return true;
    if (type == "code") {
        const std::string code = doc.root().str("code");
        if (code.size() != 6) return false;
        {
            std::lock_guard lock(mutex_);
            key_ = doc.root().str("key");
        }
        handler_(Event::Code, code);
    } else if (type == "request") {
        handler_(Event::Request, {});
    }
    return true;
}

bool Tunnel::send(const std::string& data, bool text) {
    return socket_.send(data.data(), data.size(), text);
}

} // namespace tv::assist
