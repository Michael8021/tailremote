#include "AssistPlatform.h"
#include "AssistController.h"
#include "AssistTunnel.h"
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

namespace tv::assist {
namespace {
constexpr uint64_t kIdleMs = 60 * 1000; // Long enough for an open page to reconnect after a network drop.
constexpr uint64_t kPanelGoneMs = 10 * 1000;
} // namespace

// Requests change the visible state at once; the slow part (joining threads) runs on worker_.
// `run` numbers one code-to-end cycle and `hostRun` one host, so late events are dropped.
struct Controller::Impl {
    explicit Impl(Setup s) : setup(std::move(s)) {}

    const Setup setup;
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::function<void()>> tasks;
    bool stopping = false;
    State state = State::Idle;
    std::string code;
    uint64_t run = 0, hostRun = 0;
    uint64_t idleSince = 0, panelSeen = 0;

    // Touched by worker_ only.
    std::unique_ptr<Tunnel> tunnel;
    std::unique_ptr<SessionHost> host;
    std::thread worker{[this] { work(); }};

    ~Impl() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
            ++run;
            ++hostRun;
        }
        changed.notify_all();
        worker.join();
    }

    void work() {
        std::unique_lock lock(mutex);
        while (!stopping) {
            if (tasks.empty()) {
                // Idle means nothing to time out, so nothing wakes this thread either.
                if (state == State::Idle || state == State::Offline || state == State::Failed) changed.wait(lock);
                else changed.wait_for(lock, std::chrono::seconds(1));
                expireLocked();
                continue;
            }
            auto task = std::move(tasks.front());
            tasks.pop_front();
            lock.unlock();
            task();
            task = nullptr;
            lock.lock();
        }
        lock.unlock();
        host.reset();
        tunnel.reset();
    }

    void expireLocked() {
        const uint64_t now = nowMs();
        const bool waiting = state == State::Connecting || state == State::Code;
        // A code nobody can see any more must not let anyone in.
        if ((waiting && now - panelSeen > kPanelGoneMs) ||
            (state == State::Active && idleSince != 0 && now - idleSince > kIdleMs)) {
            finishLocked(State::Idle);
        }
    }

    void queueLocked(std::function<void()> task) {
        tasks.push_back(std::move(task));
        changed.notify_all();
    }

    void enterLocked(State next) {
        state = next;
        if (next != State::Code) code.clear();
        if (setup.changed) setup.changed();
    }

    void finishLocked(State next) {
        ++run;
        ++hostRun;
        enterLocked(next);
        queueLocked([this] {
            host.reset();
            tunnel.reset();
        });
    }

    bool start() {
        std::lock_guard lock(mutex);
        panelSeen = nowMs();
        if (state != State::Idle && state != State::Offline && state != State::Failed) return false;
        enterLocked(State::Connecting);
        queueLocked([this, id = ++run] {
            host.reset();
            tunnel.reset();
            tunnel = std::make_unique<Tunnel>(setup.server, setup.deviceName, [this, id](Event event, std::string value) {
                std::lock_guard lock(mutex);
                if (id == run) onTunnelLocked(event, std::move(value));
            });
        });
        return true;
    }

    // Reading out the code is the consent: it works once, for minutes, and only a signed-in helper can enter it.
    void admitLocked() {
        enterLocked(State::Starting);
        queueLocked([this, id = ++hostRun] {
            host.reset();
            host = setup.startHost(
                tunnel ? tunnel->key() : std::string(),
                [this, id](int port) {
                    std::lock_guard lock(mutex);
                    if (id == hostRun) onHostLocked(port);
                },
                [this, id](bool any) {
                    std::lock_guard lock(mutex);
                    if (id == hostRun) idleSince = any ? 0 : nowMs();
                });
        });
    }

    void onTunnelLocked(Event event, std::string value) {
        switch (event) {
        case Event::Code:
            // Also how the relay says that the last request was withdrawn or timed out.
            ++hostRun;
            code = std::move(value);
            enterLocked(State::Code);
            queueLocked([this] { host.reset(); });
            break;
        case Event::Request:
            if (state == State::Code) admitLocked();
            break;
        case Event::End: finishLocked(State::Idle); break;
        case Event::Lost: finishLocked(state == State::Active ? State::Idle : State::Offline); break;
        }
    }

    void onHostLocked(int port) {
        if (state != State::Starting) return;
        if (port <= 0) return finishLocked(State::Failed);
        idleSince = nowMs();
        enterLocked(State::Active);
        queueLocked([this, port] {
            if (host && tunnel) tunnel->allow(static_cast<uint16_t>(port), host->token());
        });
    }
};

Controller::Controller(Setup setup) : impl_(std::make_unique<Impl>(std::move(setup))) {}
Controller::~Controller() = default;

State Controller::read(std::string& code) {
    std::lock_guard lock(impl_->mutex);
    impl_->panelSeen = nowMs();
    code = impl_->code;
    return impl_->state;
}

bool Controller::start() { return impl_->start(); }

void Controller::stop() {
    std::lock_guard lock(impl_->mutex);
    impl_->finishLocked(State::Idle);
}

} // namespace tv::assist
