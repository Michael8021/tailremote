#pragma once
#include "AssistSocket.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace tv::assist {

enum class State { Idle, Connecting, Code, Starting, Active, Offline, Failed };

// A host of its own, alive only during a session, so nothing here touches the regular host's address,
// token or sessions. Destroying it ends it.
struct SessionHost {
    virtual ~SessionHost() = default;
    virtual const std::string& token() const = 0;
};

// Owns the relay link and, once the code is used, the host that serves the session.
class Controller {
public:
    struct Setup {
        Endpoint server;
        std::string deviceName;
        // On a worker thread. ready() gets the host's loopback port, or 0 when it could not start;
        // sessions() whether anyone watches. Both from any thread, until
        // the host is destroyed.
        std::function<std::unique_ptr<SessionHost>(std::string key, std::function<void(int)> ready, std::function<void(bool)> sessions)> startHost;
        std::function<void()> changed; // The state is another one. On any thread, and must not call back.
    };
    explicit Controller(Setup setup);
    ~Controller();
    // The panel calls this all the time while it can be seen: a code nobody can see ends soon.
    State read(std::string& code);
    // False when the state does not allow it: the panel was a step behind.
    bool start();
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace tv::assist
