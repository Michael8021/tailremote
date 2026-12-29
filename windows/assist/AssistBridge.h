#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace tv::assist {

// Carries TCP-like streams over a message connection and bridges each to this host's loopback HTTP
// server. The other end is assist/internal/tunnel for the relay and assist/portal/files.js for a
// browser on the direct connection.
class Bridge {
public:
    // Takes one frame; may block until there is room. False: the connection is gone.
    using Send = std::function<bool(const std::string& frame)>;
    // Turns what an opening frame asks for into the start of an HTTP request. False: refused.
    // Without this function the stream carries raw HTTP.
    using Head = std::function<bool(std::string_view asked, std::string& head)>;

    Bridge(Send send, size_t maxData, Head head = {});
    ~Bridge() { closeStreams(); }
    Bridge(const Bridge&) = delete;
    Bridge& operator=(const Bridge&) = delete;

    void setPort(uint16_t port) { port_ = port; }
    uint16_t port() const { return port_; }
    // Never blocks. False: the other end breaks the rules.
    bool handle(std::string_view frame);
    void abortStreams();
    // Also waits until nothing uses Send any more.
    void closeStreams();

private:
    struct Stream;

    bool openStream(uint32_t id, std::string_view asked);
    bool connect(Stream& stream);
    void pumpFromHost(std::shared_ptr<Stream> stream);
    void pumpToHost(std::shared_ptr<Stream> stream);
    void drop(uint32_t id);
    void workerDone();
    bool sendFrame(uint8_t kind, uint32_t id, const char* data = nullptr, size_t size = 0);

    const Send send_;
    const size_t maxData_;
    const Head head_;
    std::atomic<uint16_t> port_{0};
    std::mutex mutex_; // Guards the rest.
    std::condition_variable changed_;
    std::vector<std::shared_ptr<Stream>> streams_;
    int workers_ = 0;
};

} // namespace tv::assist
