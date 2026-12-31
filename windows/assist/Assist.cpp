#include "AssistPlatform.h"
#include "Assist.h"
#include "AssistController.h"
#include "AssistRoute.h"
#include "AssistSystem.h"
#include "Host.h"
#include "HostInternal.h"
#include "SettingsStore.h"
#include "Standing.h"
#include "Tailnet.h"
#include "updater/Updater.h"
#include <roapi.h>
#include <optional>
#include <thread>

#ifndef TV_ASSIST_SERVER
#define TV_ASSIST_SERVER ""
#endif

namespace tv::assist {
namespace {
// The environment can name a local relay for tests, e.g. http://127.0.0.1:8790. Not in a folder that only
// administrators can write to: that exe may start with their rights without asking, and any program can
// change the environment of the next one.
std::optional<Endpoint> endpoint() {
    static const auto parsed = [] {
        char value[256]{};
        const DWORD n = runsAsStandingCopy() || updater::isInstalledBuild()
            ? 0 : GetEnvironmentVariableA("TAILREMOTE_ASSIST_SERVER", value, ARRAYSIZE(value));
        return parseEndpoint(n > 0 && n < ARRAYSIZE(value) ? value : TV_ASSIST_SERVER);
    }();
    return parsed;
}

constexpr const char* kStateNames[] = {"idle", "connecting", "code", "starting", "active", "offline", "failed"};

class HostRun final : public SessionHost {
public:
    HostRun(const Endpoint& server, std::string key, std::function<void(int)> ready, std::function<void(bool)> sessions)
        : token_(settings::generateLocalKey()) {
        thread_ = std::thread([this, server, key = std::move(key), ready = std::move(ready), sessions = std::move(sessions)] {
            RoInitialize(RO_INIT_MULTITHREADED);
            const auto route = Route::open(server, key, token_);
            AssistOptions assist;
            assist.token = token_;
            assist.openLink = [route] { return openLink(route); };
            assist.listening = [&](int listening) {
                route->hostPort = static_cast<uint16_t>(listening);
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
    ~HostRun() override {
        quitting_ = true;
        thread_.join();
    }
    const std::string& token() const override { return token_; }

private:
    const std::string token_;
    std::atomic_bool quitting_{false};
    std::thread thread_;
};
} // namespace

std::unique_ptr<SessionHost> startHost(const Endpoint& server, std::string key, std::function<void(int)> ready,
                                       std::function<void(bool)> sessions) {
    return std::make_unique<HostRun>(server, std::move(key), std::move(ready), std::move(sessions));
}

bool configured() {
    return endpoint().has_value();
}

Assistance::Assistance() {
    if (!configured()) return;
    Controller::Setup setup;
    setup.server = *endpoint();
    setup.deviceName = deviceName();
    setup.startHost = [](std::string key, std::function<void(int)> ready, std::function<void(bool)> sessions) {
        if (auto host = startSystemHost(*endpoint(), key, ready, sessions)) return host;
        return startHost(*endpoint(), std::move(key), std::move(ready), std::move(sessions));
    };
    controller_ = std::make_unique<Controller>(std::move(setup));
}
Assistance::~Assistance() = default;

void Assistance::registerRoutes(http::Server& server, host_detail::HostState& state) {
    if (!controller_) return;
    using namespace host_detail;
    auto* controller = controller_.get();
    const auto write = [controller](Res& res) {
        std::string code;
        const State now = controller->read(code);
        auto doc = MutJsonDoc::object();
        doc.root().set("state", kStateNames[static_cast<int>(now)]);
        if (now == State::Code) doc.root().set("code", code);
        reply(res, doc);
    };
    server.Get("/api/assist", [&state, write](const Req& r, Res& res) {
        if (!state.local(r)) return replyError(res, "Local access required.", 403);
        write(res);
    });
    server.Post("/api/assist", [&state, controller, write](const Req& r, Res& res) {
        if (!state.local(r)) return replyError(res, "Local access required.", 403);
        const auto body = parseBody(r.body);
        const std::string action = body.root().str("action");
        // A refused start means the panel was a step behind; the reply brings it up to date.
        if (action == "start") controller->start();
        else if (action == "stop") controller->stop();
        write(res);
    });
}

std::wstring text(std::string_view language, Text id) {
    struct Row { const char* code; const wchar_t* text[11]; };
    static constexpr Row kRows[] = {
        {"en", {L"Assist", L"Let someone help me", L"Get code", L"Connecting…", L"Copy", L"Someone is controlling this PC", L"End", L"Can't reach the server", L"Couldn't start", L"Uninstall", L"Uninstall TailRemote?"}},
        {"zh-Hans", {L"远程协助", L"请人远程帮我", L"获取连接码", L"正在连接…", L"复制", L"对方正在控制这台电脑", L"结束", L"连不上服务器", L"无法开始协助", L"卸载", L"卸载 TailRemote？"}},
        {"zh-Hant", {L"遠端協助", L"請人遠端幫我", L"取得連線碼", L"正在連線…", L"複製", L"對方正在控制這台電腦", L"結束", L"無法連上伺服器", L"無法開始協助", L"解除安裝", L"解除安裝 TailRemote？"}},
        {"ja", {L"サポート", L"遠隔で手伝ってもらう", L"コードを取得", L"接続中…", L"コピー", L"相手がこの PC を操作中", L"終了", L"サーバーに接続できません", L"開始できませんでした", L"アンインストール", L"TailRemote をアンインストールしますか？"}},
        {"ko", {L"원격 지원", L"원격으로 도움받기", L"코드 받기", L"연결 중…", L"복사", L"상대방이 이 PC를 제어 중", L"종료", L"서버에 연결할 수 없음", L"시작할 수 없음", L"제거", L"TailRemote를 제거할까요?"}},
        {"de", {L"Hilfe", L"Hilfe aus der Ferne", L"Code abrufen", L"Verbinden…", L"Kopieren", L"Dieser PC wird gesteuert", L"Beenden", L"Server nicht erreichbar", L"Start fehlgeschlagen", L"Deinstallieren", L"TailRemote deinstallieren?"}},
        {"fr", {L"Assistance", L"Me faire aider à distance", L"Obtenir un code", L"Connexion…", L"Copier", L"Ce PC est contrôlé à distance", L"Terminer", L"Serveur injoignable", L"Démarrage impossible", L"Désinstaller", L"Désinstaller TailRemote ?"}},
        {"es", {L"Asistencia", L"Recibir ayuda remota", L"Obtener código", L"Conectando…", L"Copiar", L"Están controlando este PC", L"Finalizar", L"No se puede conectar al servidor", L"No se pudo iniciar", L"Desinstalar", L"¿Desinstalar TailRemote?"}},
        {"pt", {L"Assistência", L"Receber ajuda remota", L"Obter código", L"Conectando…", L"Copiar", L"Este PC está sendo controlado", L"Encerrar", L"Servidor inacessível", L"Não foi possível iniciar", L"Desinstalar", L"Desinstalar o TailRemote?"}},
    };
    for (const auto& row : kRows) if (language == row.code) return row.text[static_cast<int>(id)];
    return kRows[0].text[static_cast<int>(id)];
}

} // namespace tv::assist
