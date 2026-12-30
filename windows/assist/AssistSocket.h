#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace tv::assist {

struct Endpoint {
    std::string host;
    uint16_t port = 443;
    bool secure = true;
};
// A host name with an optional http(s):// before and :port after it. Nothing when it is empty.
std::optional<Endpoint> parseEndpoint(std::string_view url);

// A WebSocket to the assist relay. close() may be called from any thread and cancels the others.
class RelaySocket {
public:
    static constexpr size_t kMaxMessage = 5 + 32 * 1024;
    static constexpr int kSilenceMs = 60000; // The relay pings every 20 s.
    enum class Message { None, Text, Binary };

    RelaySocket() = default;
    ~RelaySocket() { close(); }
    RelaySocket(const RelaySocket&) = delete;
    RelaySocket& operator=(const RelaySocket&) = delete;

    bool open(const Endpoint& endpoint);
    // None means that the connection is over.
    Message receive(std::string& message);
    bool send(const char* data, size_t size, bool text);
    void close();

private:
    std::mutex mutex_; // Guards the handles.
#ifdef _WIN32
    void* handle();

    void* session_ = nullptr;
    void* connection_ = nullptr;
    void* request_ = nullptr;
    void* socket_ = nullptr;
    std::mutex sendMutex_;
#else
    struct Connection;
    std::shared_ptr<Connection> connection();

    std::shared_ptr<Connection> connection_;
    std::mutex sendMutex_;
#endif
};

} // namespace tv::assist
