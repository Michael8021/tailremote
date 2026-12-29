#include "AssistFiles.h"
#include "Json.h"
#include <algorithm>
#include <utility>

namespace tv::assist {
namespace {
constexpr size_t kMaxData = 16 * 1024;

// It becomes part of a request, so nothing may end a line or a value early.
bool plain(std::string_view value) {
    return value.size() <= 16384 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || std::string_view("-_.!~*'()%").find(char(c)) != std::string_view::npos;
    });
}

bool requestHead(const std::string& token, std::string_view asked, std::string& head) {
    const auto doc = JsonDoc::parse(std::string(asked));
    if (!doc || !doc.root().isObject()) return false;
    const auto root = doc.root();
    const std::string common = " HTTP/1.1\r\nHost: assist-host\r\nCookie: tr_direct=" + token + "\r\nConnection: close\r\n";
    const std::string download = root.str("download");
    if (!download.empty()) {
        if (!plain(download)) return false;
        head = "GET /api/files/download?token=" + download + common + "\r\n";
        return true;
    }
    const std::string length = root.str("length");
    if (length.empty() || length.size() > 18 || length.find_first_not_of("0123456789") != std::string::npos) return false;
    head = "POST /api/files/upload" + common + "Origin: http://assist-host\r\nContent-Length: " + length + "\r\n";
    for (const char* name : {"X-Filename", "X-Relative-Path", "X-Transfer-Id", "X-Entry-Type", "X-Destination", "X-Destination-Path"}) {
        const std::string value = root.str(name);
        if (value.empty()) continue;
        if (!plain(value)) return false;
        head += std::string(name) + ": " + value + "\r\n";
    }
    head += "\r\n";
    return true;
}
} // namespace

Files::Files(uint16_t port, std::string token, Bridge::Send send)
    : bridge_(std::move(send), kMaxData, [token = std::move(token)](std::string_view asked, std::string& head) {
          return requestHead(token, asked, head);
      }) {
    bridge_.setPort(port);
}

void Files::receive(const uint8_t* data, size_t size) {
    if (broken_ || bridge_.handle({reinterpret_cast<const char*>(data), size})) return;
    broken_ = true;
    bridge_.abortStreams();
}

void Files::stop() {
    broken_ = true;
    bridge_.closeStreams();
}

} // namespace tv::assist
