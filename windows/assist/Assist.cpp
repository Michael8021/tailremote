#include "AssistDetour.h"
#include "AssistFiles.h"
#include "AssistRouter.h"
#include "AssistTunnel.h"
#include "Assist.h"
#include "Host.h"
#include "HostInternal.h"
#include "SettingsStore.h"
#include "Tailnet.h"
#include <windows.h>
#include <roapi.h>
#include <ws2tcpip.h>
#include <deque>
#include <optional>

#ifndef TV_ASSIST_SERVER
#define TV_ASSIST_SERVER ""
#endif

namespace tv::assist {
namespace {
constexpr uint16_t kStunPort = 3478;
constexpr uint16_t kStunAltPort = 30140;
constexpr uint64_t kIdleMs = 60 * 1000; // Long enough for an open page to reconnect after a network drop.
constexpr uint64_t kPanelGoneMs = 10 * 1000;

// The environment points a development build at a local relay, e.g. http://127.0.0.1:8790.
std::optional<Endpoint> endpoint() {
    static const std::string server = [] {
        char value[256]{};
        const DWORD n = GetEnvironmentVariableA("TAILREMOTE_ASSIST_SERVER", value, ARRAYSIZE(value));
        return std::string(n > 0 && n < ARRAYSIZE(value) ? value : TV_ASSIST_SERVER);
    }();
    std::string_view url = server;
    Endpoint out;
    if (url.starts_with("https://")) url.remove_prefix(8);
    else if (url.starts_with("http://")) {
        url.remove_prefix(7);
        out.secure = false;
        out.port = 80;
    }
    if (url.empty()) return std::nullopt;
    const auto colon = url.find(':');
    const auto host = url.substr(0, colon);
    out.host.assign(host.begin(), host.end());
    if (colon != std::string_view::npos) {
        out.port = static_cast<uint16_t>(std::strtoul(std::string(url.substr(colon + 1)).c_str(), nullptr, 10));
    }
    return out;
}

std::string resolveIPv4(const std::wstring& host) {
    ADDRINFOW hints{}, *found = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    std::string out;
    if (GetAddrInfoW(host.c_str(), nullptr, &hints, &found) == 0 && found) {
        char ip[INET_ADDRSTRLEN]{};
        if (inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(found->ai_addr)->sin_addr, ip, sizeof(ip))) out = ip;
        FreeAddrInfoW(found);
    }
    return out;
}

enum class State { Idle, Connecting, Code, Starting, Active, Offline, Failed };
constexpr const char* kStateNames[] = {"idle", "connecting", "code", "starting", "active", "offline", "failed"};

// A host of its own, alive only during a session, so nothing here touches the
// regular host's address, token or sessions.
class HostRun {
public:
    HostRun(Endpoint server, std::string key, std::function<void(int)> ready, std::function<void(bool)> sessions)
        : token_(settings::generateLocalKey()) {
        thread_ = std::thread([this, server = std::move(server), key = std::move(key), ready = std::move(ready), sessions = std::move(sessions)] {
            RoInitialize(RO_INIT_MULTITHREADED);
            AssistOptions assist;
            assist.token = token_;
            assist.stunIp = resolveIPv4(server.host);
            assist.stunPort = kStunPort;
            assist.stunAltPort = kStunAltPort;
            assist.detour = [&](uint16_t enginePort, std::string& candidate) -> std::shared_ptr<void> {
                auto detour = Detour::open(server, key, enginePort);
                if (detour) candidate = detour->candidate();
                return detour;
            };
            const auto router = RouterSearch::start(assist.stunIp);
            assist.openPort = [router](uint16_t enginePort, const std::string& publicIp, uint16_t publicPort) {
                return std::make_unique<RouterPort>(router, enginePort, publicIp, publicPort);
            };
            std::atomic<uint16_t> port{0};
            assist.openFiles = [&](Rtc::SendFile send) { return std::make_unique<Files>(port, token_, std::move(send)); };
            assist.listening = [&](int listening) {
                port = static_cast<uint16_t>(listening);
                ready(listening);
            };
            assist.sessionsChanged = sessions;
            HostTestOptions options;
            options.assist = &assist;
            std::string error;
            if (token_.empty() || !serve(true, quitting_, nullptr, nullptr, &options, &error)) {
                OutputDebugStringA(error.c_str());
                ready(0);
            }
            RoUninitialize();
        });
    }
    ~HostRun() {
        quitting_ = true;
        thread_.join();
    }
    const std::string& token() const { return token_; }

private:
    const std::string token_;
    std::atomic_bool quitting_{false};
    std::thread thread_;
};
} // namespace

bool configured() {
    return endpoint().has_value();
}

// Requests change the visible state at once; the slow part (joining threads) runs on worker_.
// `run` numbers one code-to-end cycle and `hostRun` one host, so late events are dropped.
struct Controller::Impl {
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
    std::unique_ptr<HostRun> host;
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
        const uint64_t now = GetTickCount64();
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

    void finishLocked(State next) {
        ++run;
        ++hostRun;
        state = next;
        code.clear();
        queueLocked([this] {
            host.reset();
            tunnel.reset();
        });
    }

    bool act(std::string_view action) {
        std::lock_guard lock(mutex);
        panelSeen = GetTickCount64();
        if (action == "start") {
            if (state != State::Idle && state != State::Offline && state != State::Failed) return false;
            state = State::Connecting;
            queueLocked([this, id = ++run] {
                host.reset();
                tunnel.reset();
                tunnel = std::make_unique<Tunnel>(*endpoint(), deviceName(), [this, id](Event event, std::string value) {
                    std::lock_guard lock(mutex);
                    if (id == run) onTunnelLocked(event, std::move(value));
                });
            });
            return true;
        }
        if (action != "stop") return false;
        finishLocked(State::Idle);
        return true;
    }

    // Reading out the code is the consent: it works once, for minutes, and only a signed-in helper can enter it.
    void admitLocked() {
        state = State::Starting;
        code.clear();
        queueLocked([this, id = ++hostRun] {
            host.reset();
            host = std::make_unique<HostRun>(
                *endpoint(), tunnel ? tunnel->key() : std::string(),
                [this, id](int port) {
                    std::lock_guard lock(mutex);
                    if (id == hostRun) onHostLocked(port);
                },
                [this, id](bool any) {
                    std::lock_guard lock(mutex);
                    if (id == hostRun) idleSince = any ? 0 : GetTickCount64();
                });
        });
    }

    void onTunnelLocked(Event event, std::string value) {
        switch (event) {
        case Event::Code:
            // Also how the relay says that the last request was withdrawn or timed out.
            ++hostRun;
            code = std::move(value);
            state = State::Code;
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
        state = State::Active;
        idleSince = GetTickCount64();
        queueLocked([this, port] {
            if (host && tunnel) tunnel->allow(static_cast<uint16_t>(port), host->token());
        });
    }

    void write(MutJsonVal out) {
        std::lock_guard lock(mutex);
        panelSeen = GetTickCount64();
        out.set("state", kStateNames[static_cast<int>(state)]);
        if (state == State::Code) out.set("code", code);
    }
};

Controller::Controller() : impl_(configured() ? std::make_unique<Impl>() : nullptr) {}
Controller::~Controller() = default;

void Controller::registerRoutes(http::Server& server, host_detail::HostState& state) {
    if (!impl_) return;
    using namespace host_detail;
    auto* impl = impl_.get();
    server.Get("/api/assist", [&state, impl](const Req& r, Res& res) {
        if (!state.local(r)) return replyError(res, "Local access required.", 403);
        auto doc = MutJsonDoc::object();
        impl->write(doc.root());
        reply(res, doc);
    });
    server.Post("/api/assist", [&state, impl](const Req& r, Res& res) {
        if (!state.local(r)) return replyError(res, "Local access required.", 403);
        auto body = parseBody(r.body);
        // A refused action means the panel was a step behind; the reply brings it up to date.
        impl->act(body.root().str("action"));
        auto doc = MutJsonDoc::object();
        impl->write(doc.root());
        reply(res, doc);
    });
}

std::wstring text(std::string_view language, Text id) {
    struct Row { const char* code; const wchar_t* text[9]; };
    static constexpr Row kRows[] = {
        {"en", {L"Assist", L"Let someone help me", L"Get code", L"Connecting…", L"Copy", L"Someone is controlling this PC", L"End", L"Can't reach the server", L"Couldn't start"}},
        {"zh-Hans", {L"远程协助", L"请人远程帮我", L"获取连接码", L"正在连接…", L"复制", L"对方正在控制这台电脑", L"结束", L"连不上服务器", L"无法开始协助"}},
        {"zh-Hant", {L"遠端協助", L"請人遠端幫我", L"取得連線碼", L"正在連線…", L"複製", L"對方正在控制這台電腦", L"結束", L"無法連上伺服器", L"無法開始協助"}},
        {"ja", {L"サポート", L"遠隔で手伝ってもらう", L"コードを取得", L"接続中…", L"コピー", L"相手がこの PC を操作中", L"終了", L"サーバーに接続できません", L"開始できませんでした"}},
        {"ko", {L"원격 지원", L"원격으로 도움받기", L"코드 받기", L"연결 중…", L"복사", L"상대방이 이 PC를 제어 중", L"종료", L"서버에 연결할 수 없음", L"시작할 수 없음"}},
        {"de", {L"Hilfe", L"Hilfe aus der Ferne", L"Code abrufen", L"Verbinden…", L"Kopieren", L"Dieser PC wird gesteuert", L"Beenden", L"Server nicht erreichbar", L"Start fehlgeschlagen"}},
        {"fr", {L"Assistance", L"Me faire aider à distance", L"Obtenir un code", L"Connexion…", L"Copier", L"Ce PC est contrôlé à distance", L"Terminer", L"Serveur injoignable", L"Démarrage impossible"}},
        {"es", {L"Asistencia", L"Recibir ayuda remota", L"Obtener código", L"Conectando…", L"Copiar", L"Están controlando este PC", L"Finalizar", L"No se puede conectar al servidor", L"No se pudo iniciar"}},
        {"pt", {L"Assistência", L"Receber ajuda remota", L"Obter código", L"Conectando…", L"Copiar", L"Este PC está sendo controlado", L"Encerrar", L"Servidor inacessível", L"Não foi possível iniciar"}},
    };
    for (const auto& row : kRows) if (language == row.code) return row.text[static_cast<int>(id)];
    return kRows[0].text[static_cast<int>(id)];
}

} // namespace tv::assist
