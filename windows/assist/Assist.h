#pragma once
#include <memory>
#include <string>
#include <string_view>

namespace tv::http { class Server; }
namespace tv::host_detail { struct HostState; }

namespace tv::assist {

// False when the build names no relay (TAILREMOTE_ASSIST_SERVER); the feature is then absent.
bool configured();

enum class Text { Tab, Title, GetCode, Connecting, Copy, Active, End, Offline, Failed, Uninstall, AskUninstall };
std::wstring text(std::string_view language, Text id);

// Only the local panel can reach it, through GET and POST /api/assist.
class Controller;
class Assistance {
public:
    Assistance();
    ~Assistance();
    void registerRoutes(http::Server& server, host_detail::HostState& state);

private:
    std::unique_ptr<Controller> controller_;
};

} // namespace tv::assist
