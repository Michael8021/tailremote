#pragma once
// What the shared assist code needs from the system. The Mac app compiles the same files.
#include <cstdint>
#include <string>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
using SOCKET = int;
using WSAPOLLFD = pollfd;
constexpr SOCKET INVALID_SOCKET = -1;
constexpr int SD_BOTH = SHUT_RDWR;
inline int closesocket(SOCKET s) { return ::close(s); }
inline int WSAPoll(WSAPOLLFD* fds, unsigned count, int timeoutMs) { return ::poll(fds, count, timeoutMs); }
#endif

namespace tv::assist {

// Keeps running while the computer sleeps, on both systems.
inline uint64_t nowMs() {
#ifdef _WIN32
    return GetTickCount64();
#else
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1000000;
#endif
}

inline SOCKET openSocket(int type, int protocol) {
    const SOCKET s = ::socket(AF_INET, type, protocol);
#ifndef _WIN32
    // Otherwise writing to a closed connection ends the whole program.
    const int on = 1;
    if (s != INVALID_SOCKET) setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
    return s;
}

inline bool setNonBlocking(SOCKET s, bool on = true) {
#ifdef _WIN32
    u_long value = on;
    return ioctlsocket(s, FIONBIO, &value) == 0;
#else
    const int flags = fcntl(s, F_GETFL);
    return fcntl(s, F_SETFL, on ? flags | O_NONBLOCK : flags & ~O_NONBLOCK) == 0;
#endif
}

inline std::string resolveIPv4(const std::string& host) {
    addrinfo hints{}, *found = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    std::string out;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &found) == 0 && found) {
        char ip[INET_ADDRSTRLEN]{};
        if (inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(found->ai_addr)->sin_addr, ip, sizeof(ip))) out = ip;
        freeaddrinfo(found);
    }
    return out;
}

} // namespace tv::assist
