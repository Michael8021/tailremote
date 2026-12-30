#include "AssistSocket.h"
#include <windows.h>
#include <winhttp.h>
#include <utility>

namespace tv::assist {

bool RelaySocket::open(const Endpoint& endpoint) {
    HINTERNET session = WinHttpOpen(L"TailRemote-Assist", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return false;
    WinHttpSetTimeouts(session, 10000, 10000, 20000, kSilenceMs);
    HINTERNET connection = WinHttpConnect(session, std::wstring(endpoint.host.begin(), endpoint.host.end()).c_str(), endpoint.port, 0);
    {
        std::lock_guard lock(mutex_);
        session_ = session;
        connection_ = connection;
    }
    if (!connection) return false;
    HINTERNET request = WinHttpOpenRequest(connection, L"GET", L"/assist/agent", nullptr, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, endpoint.secure ? WINHTTP_FLAG_SECURE : 0);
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
    std::lock_guard lock(mutex_);
    // close() may have cancelled the request already.
    if (request_) WinHttpCloseHandle(std::exchange(request_, nullptr));
    socket_ = socket;
    return socket != nullptr;
}

void* RelaySocket::handle() {
    std::lock_guard lock(mutex_);
    return socket_;
}

RelaySocket::Message RelaySocket::receive(std::string& message) {
    message.resize(kMaxMessage);
    size_t have = 0;
    for (;;) {
        void* socket = handle();
        DWORD read = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type{};
        if (!socket || have == message.size() ||
            WinHttpWebSocketReceive(socket, message.data() + have, static_cast<DWORD>(message.size() - have), &read, &type) != NO_ERROR ||
            type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
            return Message::None;
        }
        have += read;
        const bool text = type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
        if (text || type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
            message.resize(have);
            return text ? Message::Text : Message::Binary;
        }
    }
}

bool RelaySocket::send(const char* data, size_t size, bool text) {
    std::lock_guard sendLock(sendMutex_);
    void* socket = handle();
    return socket && WinHttpWebSocketSend(socket,
                                          text ? WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE
                                               : WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE,
                                          const_cast<char*>(data), static_cast<DWORD>(size)) == NO_ERROR;
}

void RelaySocket::close() {
    void *socket, *request, *connection, *session;
    {
        std::lock_guard lock(mutex_);
        socket = std::exchange(socket_, nullptr);
        request = std::exchange(request_, nullptr);
        connection = std::exchange(connection_, nullptr);
        session = std::exchange(session_, nullptr);
    }
    // Closing the handle is WinHTTP's way to cancel a blocking call on another thread.
    if (socket) WinHttpCloseHandle(socket);
    if (request) WinHttpCloseHandle(request);
    if (connection) WinHttpCloseHandle(connection);
    if (session) WinHttpCloseHandle(session);
}

} // namespace tv::assist
