#include "AssistPlatform.h"
#include "AssistBridge.h"
#include <algorithm>
#include <chrono>
#include <thread>
#include <utility>

namespace tv::assist {
namespace {
constexpr uint8_t kOpen = 1, kData = 2, kClose = 3, kCredit = 4;
constexpr size_t kHeader = 5;
constexpr size_t kWindow = 1024 * 1024;
constexpr size_t kMaxStreams = 16;

uint32_t readU32(const char* p) {
    const auto* b = reinterpret_cast<const uint8_t*>(p);
    return uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | b[3];
}
void appendU32(std::string& out, uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) out.push_back(char(uint8_t(v >> shift)));
}

// Windows sometimes loses a connection from a program to itself before it is made, and goes on trying with
// the same socket for 20 seconds. It normally takes less than a millisecond, and a new socket gets through.
SOCKET connectToHost(uint16_t port) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (int i = 0; port != 0 && i < 5; ++i) {
        const SOCKET sock = openSocket(SOCK_STREAM, IPPROTO_TCP);
        if (sock == INVALID_SOCKET) break;
        if (setNonBlocking(sock)) {
            ::connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
            WSAPOLLFD poll{sock, POLLWRNORM, 0};
            if (WSAPoll(&poll, 1, 1000) == 1 && !(poll.revents & (POLLERR | POLLHUP)) && setNonBlocking(sock, false)) return sock;
        }
        closesocket(sock);
    }
    return INVALID_SOCKET;
}
} // namespace

struct Bridge::Stream {
    uint32_t id = 0;
    std::string asked;
    std::mutex mutex;
    std::condition_variable changed;
    SOCKET sock = INVALID_SOCKET; // Set once connected.
    std::string pending; // From the other end, waiting for the local server.
    size_t credit = kWindow;
    bool closed = false;

    ~Stream() {
        if (sock != INVALID_SOCKET) closesocket(sock);
    }
    void close(bool abort) {
        {
            std::lock_guard lock(mutex);
            closed = true;
            // Otherwise pumpToHost still flushes what came before the end.
            if (abort) {
                pending.clear();
                if (sock != INVALID_SOCKET) shutdown(sock, SD_BOTH);
            }
        }
        changed.notify_all();
    }
};

Bridge::Bridge(Send send, size_t maxData, Head head)
    : send_(std::move(send)), maxData_(maxData), head_(std::move(head)) {}

bool Bridge::handle(std::string_view frame) {
    if (frame.size() < kHeader) return false;
    const uint8_t kind = static_cast<uint8_t>(frame[0]);
    const uint32_t id = readU32(frame.data() + 1);
    const std::string_view payload = frame.substr(kHeader);
    if (kind == kOpen) return openStream(id, payload);
    std::shared_ptr<Stream> stream;
    {
        std::lock_guard lock(mutex_);
        for (const auto& s : streams_) if (s->id == id) stream = s;
    }
    if (!stream) return true; // Already closed here; its last frames may still arrive.
    if (kind == kClose) {
        drop(id);
        // A browser gives up a transfer this way; the relay may still have data in flight.
        stream->close(static_cast<bool>(head_));
        return true;
    }
    {
        std::lock_guard lock(stream->mutex);
        if (kind == kData) {
            if (stream->pending.size() + payload.size() > kWindow) return false;
            if (!stream->closed) stream->pending.append(payload);
        } else if (kind == kCredit && payload.size() == 4) {
            const size_t grant = readU32(payload.data());
            if (grant > kWindow - stream->credit) return false;
            stream->credit += grant;
        } else {
            return false;
        }
    }
    stream->changed.notify_all();
    return true;
}

bool Bridge::openStream(uint32_t id, std::string_view asked) {
    auto stream = std::make_shared<Stream>();
    stream->id = id;
    stream->asked = asked;
    {
        std::lock_guard lock(mutex_);
        if (id == 0 || streams_.size() >= kMaxStreams ||
            std::any_of(streams_.begin(), streams_.end(), [id](const auto& s) { return s->id == id; })) return false;
        streams_.push_back(stream);
        workers_ += 2;
    }
    std::thread([this, stream] { pumpToHost(stream); }).detach();
    std::thread([this, stream] { pumpFromHost(stream); }).detach();
    return true;
}

bool Bridge::connect(Stream& stream) {
    std::string head;
    if (head_ && !head_(stream.asked, head)) return false;
    const SOCKET sock = connectToHost(port_);
    if (sock == INVALID_SOCKET) return false;
    const int noDelay = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
    bool ok = head.empty() || ::send(sock, head.data(), static_cast<int>(head.size()), 0) == static_cast<int>(head.size());
    if (ok) {
        std::lock_guard lock(stream.mutex);
        // Whoever closed the stream has not seen this socket.
        ok = !stream.closed || !stream.pending.empty();
        if (ok) stream.sock = sock;
    }
    if (!ok) closesocket(sock);
    stream.changed.notify_all();
    return ok;
}

void Bridge::drop(uint32_t id) {
    std::lock_guard lock(mutex_);
    std::erase_if(streams_, [id](const auto& s) { return s->id == id; });
}

// Workers are detached; closeStreams() waits for this count before the object or link goes away.
void Bridge::workerDone() {
    std::lock_guard lock(mutex_);
    --workers_;
    changed_.notify_all();
}

void Bridge::pumpFromHost(std::shared_ptr<Stream> stream) {
    std::vector<char> buffer(maxData_);
    SOCKET sock = INVALID_SOCKET;
    {
        std::unique_lock lock(stream->mutex);
        stream->changed.wait(lock, [&] { return stream->sock != INVALID_SOCKET || stream->closed; });
        sock = stream->sock;
    }
    while (sock != INVALID_SOCKET) {
        // Polled, because shutdown() does not reliably wake a blocked recv() on Windows.
        WSAPOLLFD poll{sock, POLLRDNORM, 0};
        const int ready = WSAPoll(&poll, 1, 250);
        {
            std::lock_guard lock(stream->mutex);
            if (stream->closed) break;
        }
        if (ready == 0) continue;
        const int n = recv(sock, buffer.data(), static_cast<int>(buffer.size()), 0);
        if (n <= 0) break;
        size_t offset = 0;
        while (offset < static_cast<size_t>(n)) {
            size_t part = 0;
            {
                std::unique_lock lock(stream->mutex);
                stream->changed.wait(lock, [&] { return stream->credit > 0 || stream->closed; });
                if (stream->closed) break;
                part = std::min(stream->credit, static_cast<size_t>(n) - offset);
                stream->credit -= part;
            }
            if (!sendFrame(kData, stream->id, buffer.data() + offset, part)) break;
            offset += part;
        }
        if (offset < static_cast<size_t>(n)) break;
    }
    bool closedAlready = false;
    {
        std::lock_guard lock(stream->mutex);
        closedAlready = stream->closed;
    }
    if (!closedAlready) {
        drop(stream->id);
        sendFrame(kClose, stream->id);
        stream->close(true);
    }
    stream.reset();
    workerDone();
}

void Bridge::pumpToHost(std::shared_ptr<Stream> stream) {
    size_t consumed = 0;
    if (!connect(*stream)) {
        drop(stream->id);
        sendFrame(kClose, stream->id);
        stream->close(true);
    }
    for (;;) {
        std::string chunk;
        {
            std::unique_lock lock(stream->mutex);
            stream->changed.wait(lock, [&] { return !stream->pending.empty() || stream->closed; });
            if (stream->pending.empty() || stream->sock == INVALID_SOCKET) break;
            // Sent in parts so the window counts bytes the local server has not taken yet.
            const size_t part = std::min(stream->pending.size(), size_t{128} * 1024);
            chunk.assign(stream->pending, 0, part);
            stream->pending.erase(0, part);
        }
        size_t offset = 0;
        while (offset < chunk.size()) {
            const int n = ::send(stream->sock, chunk.data() + offset, static_cast<int>(chunk.size() - offset), 0);
            if (n <= 0) break;
            offset += static_cast<size_t>(n);
        }
        if (offset < chunk.size()) break;
        consumed += chunk.size();
        bool closed = false;
        {
            std::lock_guard lock(stream->mutex);
            closed = stream->closed;
        }
        if (!closed && consumed >= kWindow / 4) {
            std::string grant;
            appendU32(grant, static_cast<uint32_t>(consumed));
            consumed = 0;
            sendFrame(kCredit, stream->id, grant.data(), grant.size());
        }
    }
    {
        std::lock_guard lock(stream->mutex);
        if (stream->sock != INVALID_SOCKET && stream->closed) shutdown(stream->sock, SD_BOTH);
    }
    stream.reset();
    workerDone();
}

void Bridge::abortStreams() {
    std::vector<std::shared_ptr<Stream>> streams;
    {
        std::lock_guard lock(mutex_);
        streams.swap(streams_);
    }
    for (const auto& s : streams) s->close(true);
}

void Bridge::closeStreams() {
    abortStreams();
    // Stream ids restart on a new link, so no worker of the old one may outlive it.
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this] { return workers_ == 0; });
}

bool Bridge::sendFrame(uint8_t kind, uint32_t id, const char* data, size_t size) {
    std::string frame;
    frame.reserve(kHeader + size);
    frame.push_back(static_cast<char>(kind));
    appendU32(frame, id);
    if (size) frame.append(data, size);
    return send_(frame);
}

} // namespace tv::assist
