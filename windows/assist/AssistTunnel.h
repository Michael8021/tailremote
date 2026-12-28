#pragma once
#include <winsock2.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace tv::assist {

struct Endpoint {
    std::wstring host;
    uint16_t port = 443;
    bool secure = true;
};

enum class Event {
    Code,    // A new connection code; any earlier request is void.
    Request, // A viewer entered the code.
    End,     // The relay or viewer ended the session.
    Lost,    // The relay is unreachable.
};

// One outbound WebSocket to the assist relay. After allow(), the relay may open streams
// over it, each bridged to the loopback HTTP server. Framing: assist/internal/tunnel.
class Tunnel {
public:
    // The handler runs on a tunnel thread.
    using Handler = std::function<void(Event, std::string code)>;

    Tunnel(Endpoint endpoint, std::string name, Handler handler);
    ~Tunnel();
    Tunnel(const Tunnel&) = delete;
    Tunnel& operator=(const Tunnel&) = delete;

    void allow(uint16_t port, const std::string& token);
    void deny();

private:
    struct Stream;

    void run();
    void watch();
    bool connect();
    // Returns true when the relay ended the session, false when the link failed.
    bool receive();
    bool onText(const std::string& text, bool& ended);
    bool onFrame(const std::string& frame);
    void openStream(uint32_t id);
    void pumpFromHost(std::shared_ptr<Stream> stream);
    void pumpToHost(std::shared_ptr<Stream> stream);
    void drop(uint32_t id);
    void closeStreams();
    void closeSocket();
    void* socket();
    bool send(const std::string& data, bool text);
    bool sendFrame(uint8_t kind, uint32_t id, const char* data = nullptr, size_t size = 0);
    bool sleepUnlessStopping(int ms);

    const Endpoint endpoint_;
    const std::string name_;
    const Handler handler_;

    std::mutex mutex_; // Guards everything down to workers_.
    std::condition_variable changed_;
    void* session_ = nullptr;
    void* connection_ = nullptr;
    void* request_ = nullptr;
    void* socket_ = nullptr;
    std::string key_;
    std::vector<std::shared_ptr<Stream>> streams_;
    int workers_ = 0;

    std::mutex sendMutex_;
    std::atomic<uint16_t> port_{0};
    std::atomic<uint64_t> lastReceived_{0};
    std::atomic<uint64_t> stopAt_{0};
    std::atomic_bool stopping_{false};
    std::atomic_bool finished_{false};
    std::thread thread_;
    std::thread watcher_;
};

} // namespace tv::assist
