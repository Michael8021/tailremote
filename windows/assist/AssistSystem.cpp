#include "AssistPlatform.h"
#include "AssistSystem.h"
#include "Firewall.h"
#include "ProtectedFs.h"
#include "Service.h"
#include "SettingsStore.h"
#include "Standing.h"
#include "media/TimerResolution.h"
#include "media/WgcTrayBridge.h"
#include <sddl.h>
#include <atomic>
#include <future>
#include <mutex>
#include <thread>

namespace tv::assist {
namespace {
constexpr wchar_t kPipePrefix[] = L"\\\\.\\pipe\\TailRemote.Assist.";

// Lines of text both ways: "server" and "key" there, "token", "port" and "sessions" back.
class Pipe {
public:
    explicit Pipe(HANDLE handle) : handle_(handle) {}
    ~Pipe() { CloseHandle(handle_); }
    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;

    bool send(const std::string& line) {
        std::lock_guard lock(sending_);
        const std::string text = line + "\n";
        DWORD done = 0;
        return transfer([&](OVERLAPPED* io) { return WriteFile(handle_, text.data(), static_cast<DWORD>(text.size()), nullptr, io); }, 5000, done) &&
               done == text.size();
    }
    // False once the other side is gone, or after close().
    bool receive(std::string& line, DWORD timeoutMs = INFINITE) {
        for (;;) {
            if (const auto end = buffer_.find('\n'); end != std::string::npos) {
                line = buffer_.substr(0, end);
                buffer_.erase(0, end + 1);
                return true;
            }
            char data[512];
            DWORD done = 0;
            if (buffer_.size() > 4096 ||
                !transfer([&](OVERLAPPED* io) { return ReadFile(handle_, data, sizeof(data), nullptr, io); }, timeoutMs, done) || !done) return false;
            buffer_.append(data, done);
        }
    }
    bool accept(DWORD timeoutMs) {
        DWORD done = 0;
        return transfer([&](OVERLAPPED* io) {
            if (ConnectNamedPipe(handle_, io)) return TRUE;
            if (GetLastError() != ERROR_PIPE_CONNECTED) return FALSE;
            SetEvent(io->hEvent);
            return TRUE;
        }, timeoutMs, done);
    }
    void close() { SetEvent(closed_.h); }
    HANDLE handle() const { return handle_; }

private:
    struct Event {
        HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ~Event() { if (h) CloseHandle(h); }
    };
    template<class F> bool transfer(F&& begin, DWORD timeoutMs, DWORD& done) {
        Event finished;
        OVERLAPPED io{};
        io.hEvent = finished.h;
        if (!finished.h || (!begin(&io) && GetLastError() != ERROR_IO_PENDING)) return false;
        const HANDLE waits[] = {finished.h, closed_.h};
        if (WaitForMultipleObjects(2, waits, FALSE, timeoutMs) != WAIT_OBJECT_0) CancelIoEx(handle_, &io);
        return GetOverlappedResult(handle_, &io, &done, TRUE) != FALSE;
    }

    const HANDLE handle_;
    Event closed_;
    std::mutex sending_;
    std::string buffer_;
};

std::string after(const std::string& line, std::string_view name) {
    return line.starts_with(name) ? line.substr(name.size()) : std::string();
}

class SystemRun final : public SessionHost {
public:
    static std::unique_ptr<SystemRun> start(const Endpoint& server, const std::string& key, std::function<void(int)> ready,
                                            std::function<void(bool)> sessions) {
        auto run = std::unique_ptr<SystemRun>(new SystemRun);
        const auto exe = placeSessionCopy();
        const auto name = settings::generateLocalKey();
        if (exe.empty() || name.empty()) return nullptr;
        const std::wstring id(name.begin(), name.end());
        // Only for the system and administrators, and nobody can have made one of this name before.
        PSECURITY_DESCRIPTOR rights = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, &rights, nullptr)) return nullptr;
        SECURITY_ATTRIBUTES security{sizeof(security), rights, FALSE};
        const HANDLE pipe = CreateNamedPipeW((kPipePrefix + id).c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                             PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 4096, 4096, 0, &security);
        LocalFree(rights);
        if (pipe == INVALID_HANDLE_VALUE) return nullptr;
        run->pipe_ = std::make_unique<Pipe>(pipe);
        std::string line;
        ULONG pid = 0;
        if (!launchAsSystem(exe, L"--assist-session " + id) || !run->pipe_->accept(10000) || !GetNamedPipeClientProcessId(pipe, &pid)) return nullptr;
        run->process_ = OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (!run->pipe_->send("server " + std::string(server.secure ? "https://" : "http://") + server.host + ":" + std::to_string(server.port)) ||
            !run->pipe_->send("key " + key) || !run->pipe_->receive(line, 10000) || (run->token_ = after(line, "token ")).empty()) return nullptr;
        // The system cannot use the fast way to capture the desktop. This process does it, as with remote unlock.
        run->bridge_ = std::thread(runWgcTrayBridgeServer, std::cref(run->ending_));
        run->reader_ = std::thread([self = run.get(), ready = std::move(ready), sessions = std::move(sessions)] {
            std::string text;
            bool told = false;
            while (self->pipe_->receive(text)) {
                if (const auto port = after(text, "port "); !port.empty()) told = true, ready(std::atoi(port.c_str()));
                else if (const auto any = after(text, "sessions "); !any.empty()) sessions(any == "1");
            }
            if (!told) ready(0);
            else sessions(false);
        });
        return run;
    }
    ~SystemRun() override {
        if (pipe_) pipe_->close();
        if (reader_.joinable()) reader_.join();
        pipe_.reset(); // Tells the other process to end.
        if (process_) {
            WaitForSingleObject(process_, 10000);
            CloseHandle(process_);
        }
        ending_ = true; // After that process, which is served until it ends.
        if (bridge_.joinable()) bridge_.join();
        ensureAssistRule(false); // It was for the other exe meanwhile.
        removeSessionCopy();
    }
    const std::string& token() const override { return token_; }

private:
    SystemRun() = default;
    std::string token_;
    std::atomic_bool ending_{false};
    std::unique_ptr<Pipe> pipe_;
    HANDLE process_ = nullptr;
    std::thread reader_, bridge_;
};
} // namespace

std::unique_ptr<SessionHost> startSystemHost(const Endpoint& server, const std::string& key, std::function<void(int)> ready,
                                             std::function<void(bool)> sessions) {
    if (!fs::isCurrentProcessElevated() || settings::runsAsSystem()) return nullptr;
    return SystemRun::start(server, key, std::move(ready), std::move(sessions));
}

int runSystemHost(const std::wstring& id) {
    if (!settings::runsAsSystem()) return 1;
    const HANDLE handle = CreateFileW((kPipePrefix + id).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                      FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return 1;
    allowHighTimerResolution();
    WSADATA sockets{}; // Before the server's name is looked up; nothing else in this process has done it by then.
    WSAStartup(MAKEWORD(2, 2), &sockets);
    Pipe pipe(handle);
    ULONG parent = 0;
    if (GetNamedPipeServerProcessId(handle, &parent)) trustTray(parent);
    std::string server, key, line;
    if (!pipe.receive(server, 10000) || !pipe.receive(key, 10000)) return 1;
    const auto address = parseEndpoint(after(server, "server "));
    key = after(key, "key ");
    if (!address) return 1;
    ensureAssistRule(false);
    std::promise<void> introduced; // The token comes first.
    auto host = startHost(*address, key,
        [&pipe, first = introduced.get_future().share()](int port) { first.wait(); pipe.send("port " + std::to_string(port)); },
        [&pipe](bool any) { pipe.send(any ? "sessions 1" : "sessions 0"); });
    pipe.send("token " + host->token());
    introduced.set_value();
    while (pipe.receive(line)) {}
    // Whatever happens, no process with these rights stays behind.
    std::thread([] { Sleep(8000); TerminateProcess(GetCurrentProcess(), 1); }).detach();
    host.reset();
    return 0;
}

} // namespace tv::assist
