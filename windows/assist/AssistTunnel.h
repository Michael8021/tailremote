#pragma once
#include "AssistBridge.h"
#include "AssistSocket.h"
#include <winsock2.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace tv::assist {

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
    std::string key(); // Names this session to the relay. Empty before the first code.

private:
    void run();
    void watch();
    bool connect();
    // Returns true when the relay ended the session, false when the link failed.
    bool receive();
    bool onText(const std::string& text, bool& ended);
    void closeSocket();
    bool send(const std::string& data, bool text);
    bool sleepUnlessStopping(int ms);

    const Endpoint endpoint_;
    const std::string name_;
    const Handler handler_;

    std::mutex mutex_; // Guards key_.
    std::condition_variable changed_;
    std::string key_;

    RelaySocket socket_;
    Bridge bridge_;
    std::atomic<uint64_t> lastReceived_{0};
    std::atomic<uint64_t> stopAt_{0};
    std::atomic_bool stopping_{false};
    std::atomic_bool finished_{false};
    std::thread thread_;
    std::thread watcher_;
};

} // namespace tv::assist
