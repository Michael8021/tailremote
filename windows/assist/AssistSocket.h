#pragma once
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

namespace tv::assist {

struct Endpoint {
    std::wstring host;
    uint16_t port = 443;
    bool secure = true;
};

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
    void* handle();

    std::mutex mutex_; // Guards the handles.
    void* session_ = nullptr;
    void* connection_ = nullptr;
    void* request_ = nullptr;
    void* socket_ = nullptr;
    std::mutex sendMutex_;
};

} // namespace tv::assist
