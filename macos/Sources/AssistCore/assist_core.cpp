#include "assist_core.h"
#include "AssistController.h"
#include "AssistRoute.h"
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <utility>

#ifndef TR_ASSIST_SERVER
#define TR_ASSIST_SERVER ""
#endif

using namespace tv::assist;

namespace {
std::string newToken() {
    uint8_t bytes[32];
    arc4random_buf(bytes, sizeof(bytes));
    std::string out;
    for (const uint8_t b : bytes) {
        out += "0123456789abcdef"[b >> 4];
        out += "0123456789abcdef"[b & 15];
    }
    return out;
}
} // namespace

struct tr_assist_link {
    std::unique_ptr<SessionLink> link;
};

struct tr_assist {
    struct Run {
        uint64_t id;
        std::shared_ptr<Route> route;
        std::function<void(int)> ready;
        std::function<void(bool)> watched;
    };
    // The app's host, as the controller sees it.
    struct Host final : SessionHost {
        Host(tr_assist& a, std::string key, std::function<void(int)> ready, std::function<void(bool)> watched)
            : owner(a), route(Route::open(a.server, std::move(key), newToken())) {
            {
                std::lock_guard lock(owner.mutex);
                id = ++owner.lastRun;
                owner.run = Run{id, route, std::move(ready), std::move(watched)};
            }
            owner.callbacks.start_host(owner.callbacks.user, id, route->token.c_str());
        }
        ~Host() override {
            {
                std::lock_guard lock(owner.mutex);
                owner.run = {};
            }
            owner.callbacks.stop_host(owner.callbacks.user, id);
        }
        const std::string& token() const override { return route->token; }

        tr_assist& owner;
        const std::shared_ptr<Route> route;
        uint64_t id = 0;
    };

    tr_assist(Endpoint endpoint, std::string name, tr_assist_callbacks_t c) : server(std::move(endpoint)), callbacks(c) {
        Controller::Setup setup;
        setup.server = server;
        setup.deviceName = std::move(name);
        setup.startHost = [this](std::string key, std::function<void(int)> ready, std::function<void(bool)> watched) {
            return std::make_unique<Host>(*this, std::move(key), std::move(ready), std::move(watched));
        };
        setup.changed = [this] { callbacks.changed(callbacks.user); };
        controller = std::make_unique<Controller>(std::move(setup));
    }

    const Endpoint server;
    const tr_assist_callbacks_t callbacks;
    std::mutex mutex; // Guards the next two. Held while calling the controller, which never holds its own while calling us.
    Run run{};
    uint64_t lastRun = 0;
    std::unique_ptr<Controller> controller;
};

const char *tr_assist_server(void) {
    // The environment points a development build at a local relay, e.g. http://127.0.0.1:8790.
    const char *local = std::getenv("TAILREMOTE_ASSIST_SERVER");
    const char *server = local && *local ? local : TR_ASSIST_SERVER;
    return parseEndpoint(server) ? server : nullptr;
}

const char *tr_assist_update_server(void) { return *TR_ASSIST_SERVER ? TR_ASSIST_SERVER : nullptr; }

tr_assist_t *tr_assist_create(const char *server, const char *device_name, tr_assist_callbacks_t callbacks) {
    const auto endpoint = parseEndpoint(server);
    return endpoint ? new tr_assist(*endpoint, device_name, callbacks) : nullptr;
}

void tr_assist_destroy(tr_assist_t *assist) { delete assist; }

tr_assist_state_t tr_assist_read(tr_assist_t *assist, char code[8]) {
    std::string now;
    const State state = assist->controller->read(now);
    strlcpy(code, now.c_str(), 8);
    return static_cast<tr_assist_state_t>(state);
}

void tr_assist_start(tr_assist_t *assist) { assist->controller->start(); }
void tr_assist_stop(tr_assist_t *assist) { assist->controller->stop(); }

void tr_assist_host_ready(tr_assist_t *assist, uint64_t run, uint16_t port) {
    std::lock_guard lock(assist->mutex);
    if (assist->run.id != run || !assist->run.route) return;
    assist->run.route->hostPort = port;
    assist->run.ready(port);
}

void tr_assist_host_watched(tr_assist_t *assist, uint64_t run, bool watched) {
    std::lock_guard lock(assist->mutex);
    if (assist->run.id == run && assist->run.route) assist->run.watched(watched);
}

tr_assist_link_t *tr_assist_link_open(tr_assist_t *assist, uint64_t run) {
    std::lock_guard lock(assist->mutex);
    if (assist->run.id != run || !assist->run.route) return nullptr;
    return new tr_assist_link{openLink(assist->run.route)};
}

void tr_assist_link_prepare(tr_assist_link_t *link, tailrtc_s *rtc) { link->link->prepare(rtc); }

bool tr_assist_link_complete(tr_assist_link_t *link, tailrtc_s *rtc, char *answer, size_t capacity, const char *offer) {
    const std::string out = link->link->complete(rtc, answer, offer);
    return strlcpy(answer, out.c_str(), capacity) < capacity;
}

void tr_assist_link_receive(tr_assist_link_t *link, const uint8_t *data, size_t size) { link->link->receive(data, size); }
void tr_assist_link_stop(tr_assist_link_t *link) { link->link->stop(); }
void tr_assist_link_destroy(tr_assist_link_t *link) { delete link; }
