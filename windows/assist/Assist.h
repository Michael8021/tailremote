#pragma once
#include <memory>
#include <string>
#include <string_view>

namespace tv::http { class Server; }
namespace tv::host_detail { struct HostState; }

namespace tv::assist {

// False when the build names no relay (TAILREMOTE_ASSIST_SERVER); the feature is then absent.
bool configured();

enum class Text { Tab, Title, GetCode, Connecting, Copy, Request, Allow, Deny, Active, End, Offline, Failed };
std::wstring text(std::string_view language, Text id);

// Owns the relay link and, once allowed, the second host that serves it.
// Only the local panel can reach it, through GET and POST /api/assist.
class Controller {
public:
    Controller();
    ~Controller();
    void registerRoutes(http::Server& server, host_detail::HostState& state);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace tv::assist
