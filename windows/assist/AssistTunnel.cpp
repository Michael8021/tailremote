#include "AssistTunnel.h"
#include "Json.h"
#include <windows.h>
#include <winhttp.h>
#include <ws2tcpip.h>
#include <algorithm>
#include <utility>

namespace tv::assist {
namespace {
constexpr uint8_t kOpen = 1, kData = 2, kClose = 3, kCredit = 4;
constexpr size_t kHeader = 5;
constexpr size_t kMaxData = 32 * 1024;
constexpr size_t kWindow = 1024 * 1024;
constexpr size_t kMaxStreams = 16;
constexpr uint64_t kSilenceMs = 60000; // The relay pings every 20 s.
constexpr uint64_t kResumeMs = 55000;  // The relay keeps a lost session for 60 s.

uint32_t readU32(const char* p) {
    const auto* b = reinterpret_cast<const uint8_t*>(p);
    return uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | b[3];
}
void appendU32(std::string& out, uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) out.push_back(char(uint8_t(v >> shift)));
}
} // namespace

struct Tunnel::Stream {
    uint32_t id = 0;
    SOCKET sock = INVALID_SOCKET;
    std::mutex mutex;
    std::condition_variable changed;
    std::string pending; // From the relay, waiting for the local server.
    size_t credit = kWindow;
    bool closed = false;

    ~Stream() {
        if (sock != INVALID_SOCKET) closesocket(sock);
    }
    void close(bool abort) {
        {
            std::lock_guard lock(mutex);
            closed = true;
            if (abort) pending.clear();
        }
        // Otherwise pumpToHost still flushes what the relay sent before closing.
        if (abort) shutdown(sock, SD_BOTH);
        changed.notify_all();
    }
};

Tunnel::Tunnel(Endpoint endpoint, std::string name, Handler handler)
    : endpoint_(std::move(endpoint)), name_(std::move(name)), handler_(std::move(handler)) {
    thread_ = std::thread([this] { run(); });
    watcher_ = std::thread([this] { watch(); });
}

Tunnel::~Tunnel() {
    stopAt_ = GetTickCount64();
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
    port_ = port;
    auto doc = MutJsonDoc::object();
    doc.root().set("type", "allow").set("token", token);
    send(doc.dump(), true);
}

void Tunnel::deny() {
    send("{\"type\":\"deny\"}", true);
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
            closeStreams();
            if (stopping_) return;
            if (ended) return handler_(Event::End, {});
        } else {
            closeSocket();
        }
        if (stopping_) return;
        // Only an allowed session can be resumed; the media itself keeps flowing meanwhile.
        const uint64_t now = GetTickCount64();
        if (lostAt == 0) lostAt = now;
        if (port_ == 0 || now - lostAt > kResumeMs) return handler_(Event::Lost, {});
        if (!sleepUnlessStopping(2000)) return;
    }
}

void Tunnel::watch() {
    while (!finished_) {
        {
            std::unique_lock lock(mutex_);
            changed_.wait_for(lock, std::chrono::milliseconds(500));
        }
        const uint64_t now = GetTickCount64();
        const uint64_t last = lastReceived_;
        if ((last != 0 && now > last && now - last > kSilenceMs) ||
            (stopping_ && now - stopAt_ > 1500)) {
            closeSocket();
        }
    }
}

bool Tunnel::connect() {
    lastReceived_ = 0;
    HINTERNET session = WinHttpOpen(L"TailRemote-Assist", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return false;
    WinHttpSetTimeouts(session, 10000, 10000, 20000, static_cast<int>(kSilenceMs));
    HINTERNET connection = WinHttpConnect(session, endpoint_.host.c_str(), endpoint_.port, 0);
    {
        std::lock_guard lock(mutex_);
        session_ = session;
        connection_ = connection;
    }
    if (!connection) return false;
    HINTERNET request = WinHttpOpenRequest(connection, L"GET", L"/assist/agent", nullptr, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, endpoint_.secure ? WINHTTP_FLAG_SECURE : 0);
    if (!request) return false;
    {
        std::lock_guard lock(mutex_);
        request_ = request;
    }
    DWORD status = 0, size = sizeof(status);
    HINTERNET socket = nullptr;
    if (WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) &&
        WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(request, nullptr) &&
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX) &&
        status == HTTP_STATUS_SWITCH_PROTOCOLS) {
        socket = WinHttpWebSocketCompleteUpgrade(request, 0);
    }
    {
        // closeSocket() may have cancelled the request already.
        std::lock_guard lock(mutex_);
        if (request_) WinHttpCloseHandle(std::exchange(request_, nullptr));
    }
    if (!socket) return false;

    auto hello = MutJsonDoc::object();
    hello.root().set("type", "hello").set("name", name_);
    {
        std::lock_guard lock(mutex_);
        socket_ = socket;
        if (port_ != 0) hello.root().set("key", key_);
    }
    lastReceived_ = GetTickCount64();
    return send(hello.dump(), true);
}

void* Tunnel::socket() {
    std::lock_guard lock(mutex_);
    return socket_;
}

void Tunnel::closeSocket() {
    void *socket, *request, *connection, *session;
    {
        std::lock_guard lock(mutex_);
        socket = std::exchange(socket_, nullptr);
        request = std::exchange(request_, nullptr);
        connection = std::exchange(connection_, nullptr);
        session = std::exchange(session_, nullptr);
    }
    lastReceived_ = 0;
    // Closing the handle is WinHTTP's way to cancel a blocking call on another thread.
    if (socket) WinHttpCloseHandle(socket);
    if (request) WinHttpCloseHandle(request);
    if (connection) WinHttpCloseHandle(connection);
    if (session) WinHttpCloseHandle(session);
}

bool Tunnel::receive() {
    std::vector<char> buffer(kHeader + kMaxData);
    std::string message;
    for (;;) {
        void* handle = socket();
        if (!handle) return false;
        DWORD read = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type{};
        if (WinHttpWebSocketReceive(handle, buffer.data(), static_cast<DWORD>(buffer.size()), &read, &type) != NO_ERROR ||
            type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
            return false;
        }
        lastReceived_ = GetTickCount64();
        if (message.size() + read > kHeader + kMaxData) return false;
        message.append(buffer.data(), read);
        if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
            bool ended = false;
            if (!onText(message, ended)) return ended;
            message.clear();
        } else if (type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
            if (!onFrame(message)) return false;
            message.clear();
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

bool Tunnel::onFrame(const std::string& frame) {
    if (frame.size() < kHeader) return false;
    const uint8_t kind = static_cast<uint8_t>(frame[0]);
    const uint32_t id = readU32(frame.data() + 1);
    const size_t size = frame.size() - kHeader;
    if (kind == kOpen) {
        openStream(id);
        return true;
    }
    std::shared_ptr<Stream> stream;
    {
        std::lock_guard lock(mutex_);
        for (const auto& s : streams_) if (s->id == id) stream = s;
    }
    if (!stream) return true; // Already closed here; its last frames may still arrive.
    if (kind == kClose) {
        drop(id);
        stream->close(false);
        return true;
    }
    {
        std::lock_guard lock(stream->mutex);
        if (kind == kData) {
            if (stream->pending.size() + size > kWindow) return false;
            stream->pending.append(frame, kHeader, size);
        } else if (kind == kCredit && size == 4) {
            const size_t grant = readU32(frame.data() + kHeader);
            if (grant > kWindow - stream->credit) return false;
            stream->credit += grant;
        } else {
            return false;
        }
    }
    stream->changed.notify_all();
    return true;
}

void Tunnel::openStream(uint32_t id) {
    auto stream = std::make_shared<Stream>();
    stream->id = id;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port_);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    stream->sock = port_ == 0 ? INVALID_SOCKET : ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    bool ok = stream->sock != INVALID_SOCKET &&
              ::connect(stream->sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    if (ok) {
        BOOL noDelay = TRUE;
        setsockopt(stream->sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char*>(&noDelay), sizeof(noDelay));
        std::lock_guard lock(mutex_);
        ok = !stopping_ && streams_.size() < kMaxStreams;
        if (ok) {
            streams_.push_back(stream);
            workers_ += 2;
        }
    }
    if (!ok) {
        sendFrame(kClose, id);
        return;
    }
    std::thread([this, stream] { pumpFromHost(stream); }).detach();
    std::thread([this, stream] { pumpToHost(stream); }).detach();
}

void Tunnel::drop(uint32_t id) {
    std::lock_guard lock(mutex_);
    std::erase_if(streams_, [id](const auto& s) { return s->id == id; });
}

// Workers are detached; closeStreams() waits for this count before the object or link goes away.
#define TV_ASSIST_WORKER_DONE()              \
    do {                                     \
        std::lock_guard doneLock(mutex_);    \
        --workers_;                          \
        changed_.notify_all();               \
    } while (0)

void Tunnel::pumpFromHost(std::shared_ptr<Stream> stream) {
    std::vector<char> buffer(kMaxData);
    for (;;) {
        // Polled, because shutdown() does not reliably wake a blocked recv() on Windows.
        WSAPOLLFD poll{stream->sock, POLLRDNORM, 0};
        const int ready = WSAPoll(&poll, 1, 250);
        {
            std::lock_guard lock(stream->mutex);
            if (stream->closed) break;
        }
        if (ready == 0) continue;
        const int n = recv(stream->sock, buffer.data(), static_cast<int>(buffer.size()), 0);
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
    bool byRelay = false;
    {
        std::lock_guard lock(stream->mutex);
        byRelay = stream->closed;
    }
    if (!byRelay) {
        drop(stream->id);
        sendFrame(kClose, stream->id);
        stream->close(true);
    }
    stream.reset();
    TV_ASSIST_WORKER_DONE();
}

void Tunnel::pumpToHost(std::shared_ptr<Stream> stream) {
    size_t consumed = 0;
    for (;;) {
        std::string chunk;
        {
            std::unique_lock lock(stream->mutex);
            stream->changed.wait(lock, [&] { return !stream->pending.empty() || stream->closed; });
            if (stream->pending.empty()) break;
            // Sent in parts so the window counts bytes the local server has not taken yet.
            const size_t part = std::min(stream->pending.size(), kMaxData * 4);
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
    shutdown(stream->sock, SD_BOTH);
    stream.reset();
    TV_ASSIST_WORKER_DONE();
}
#undef TV_ASSIST_WORKER_DONE

void Tunnel::closeStreams() {
    std::vector<std::shared_ptr<Stream>> streams;
    {
        std::lock_guard lock(mutex_);
        streams.swap(streams_);
    }
    for (const auto& s : streams) s->close(true);
    // Stream ids restart on a new link, so no worker of the old one may outlive it.
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this] { return workers_ == 0; });
}

bool Tunnel::sendFrame(uint8_t kind, uint32_t id, const char* data, size_t size) {
    std::string frame;
    frame.reserve(kHeader + size);
    frame.push_back(static_cast<char>(kind));
    appendU32(frame, id);
    if (size) frame.append(data, size);
    return send(frame, false);
}

bool Tunnel::send(const std::string& data, bool text) {
    std::lock_guard sendLock(sendMutex_);
    void* handle = socket();
    return handle && WinHttpWebSocketSend(handle,
                                          text ? WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE
                                               : WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE,
                                          const_cast<char*>(data.data()), static_cast<DWORD>(data.size())) == NO_ERROR;
}

} // namespace tv::assist
