#include "Standing.h"
#include "ProtectedFs.h"
#include "Service.h"
#include "Tailnet.h"
#include "WinFs.h"
#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <shlobj.h>
#include <taskschd.h>
#include <wrl/client.h>
#include <atomic>
#include <vector>

namespace tv {
namespace {
using Microsoft::WRL::ComPtr;

constexpr wchar_t kTaskName[] = L"TailRemote";

struct ComScope {
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComScope() { if (SUCCEEDED(hr)) CoUninitialize(); }
};

struct Text {
    BSTR value;
    explicit Text(const std::wstring& s) : value(SysAllocStringLen(s.data(), static_cast<UINT>(s.size()))) {}
    ~Text() { SysFreeString(value); }
    Text(const Text&) = delete;
    Text& operator=(const Text&) = delete;
};

ComPtr<ITaskFolder> taskFolder() {
    ComPtr<ITaskService> service;
    if (FAILED(CoCreateInstance(__uuidof(TaskScheduler), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&service)))) return {};
    const VARIANT none{};
    ComPtr<ITaskFolder> folder;
    if (FAILED(service->Connect(none, none, none, none)) || FAILED(service->GetFolder(Text(L"\\").value, &folder))) return {};
    return folder;
}

std::wstring userSid(HANDLE token) {
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<BYTE> data(size);
    LPWSTR raw = nullptr;
    if (!size || !GetTokenInformation(token, TokenUser, data.data(), size, &size) ||
        !ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(data.data())->User.Sid, &raw)) return {};
    std::wstring sid(raw);
    LocalFree(raw);
    return sid;
}

// The person at this PC. With remote unlock on, the host runs as the system.
std::wstring personSid() {
    HANDLE token = nullptr;
    if (!WTSQueryUserToken(WTSGetActiveConsoleSessionId(), &token) &&
        !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    auto sid = userSid(token);
    CloseHandle(token);
    return sid == L"S-1-5-18" ? std::wstring{} : sid;
}

bool readLoginTask() {
    ComScope com;
    ComPtr<IRegisteredTask> task;
    VARIANT_BOOL enabled = VARIANT_FALSE;
    auto folder = taskFolder();
    return folder && SUCCEEDED(folder->GetTask(Text(kTaskName).value, &task)) &&
           SUCCEEDED(task->get_Enabled(&enabled)) && enabled != VARIANT_FALSE;
}

// The panel asks every two seconds.
std::atomic_int taskState = -1;
} // namespace

std::wstring standingExe() {
    PWSTR base = nullptr;
    std::wstring path;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &base)) && base)
        path = fs::join(fs::join(base, L"TailRemote Single"), L"TailRemote.exe");
    CoTaskMemFree(base);
    return path;
}

bool runsAsStandingCopy() {
    const auto own = executablePath();
    return !own.empty() && _wcsicmp(own.c_str(), standingExe().c_str()) == 0;
}

bool installedBesides() {
    return RegGetValueW(HKEY_LOCAL_MACHINE, L"Software\\TailRemote", L"InstallLocation", RRF_RT_REG_SZ,
                        nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

uint64_t fileVersion(const std::wstring& path) {
    DWORD ignored = 0;
    std::vector<BYTE> data(GetFileVersionInfoSizeW(path.c_str(), &ignored));
    VS_FIXEDFILEINFO* info = nullptr;
    UINT size = 0;
    if (data.empty() || !GetFileVersionInfoW(path.c_str(), 0, static_cast<DWORD>(data.size()), data.data()) ||
        !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &size) || !info) return 0;
    return (static_cast<uint64_t>(info->dwFileVersionMS) << 32) | info->dwFileVersionLS;
}

bool placeStandingCopy() {
    const auto own = executablePath();
    const auto target = standingExe();
    if (own.empty() || target.empty() || !fs::isCurrentProcessElevated()) return false;
    if (runsAsStandingCopy()) return true;
    if (!fs::ensureProtectedDirectory(fs::parentPath(target), fs::kProtectedInstallDirSddl)) return false;
    if (fs::exists(target) && fileVersion(target) >= fileVersion(own)) return fs::isTrustedServiceExecutable(target);
    const auto fresh = target + L".new";
    DeleteFileW(fresh.c_str());
    if (!fs::copyFileNoReparse(own, fresh) || !fs::applyProtectedInstallSecurity(fresh, false)) return false;
    // A process that was just told to end holds its file for a moment.
    for (int i = 0; i < 50; ++i) {
        if (MoveFileExW(fresh.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
        Sleep(100);
    }
    DeleteFileW(fresh.c_str());
    return false;
}

void refreshStandingCopy() {
    const auto target = standingExe();
    if (installedBesides() || runsAsStandingCopy() || !fs::exists(target) || !fs::isCurrentProcessElevated() ||
        fileVersion(target) >= fileVersion(executablePath())) return;
    const bool service = serviceManaged();
    if (service && !stopService()) return;
    placeStandingCopy();
    if (service) startService();
}

bool loginTask() {
    int state = taskState.load();
    if (state < 0) taskState = state = readLoginTask();
    return state == 1;
}

bool setLoginTask(bool on) {
    ComScope com;
    auto folder = taskFolder();
    if (!folder) return false;
    if (!on) {
        const HRESULT hr = folder->DeleteTask(Text(kTaskName).value, 0);
        if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) return false;
        taskState = 0;
        return true;
    }
    const auto sid = personSid();
    if (sid.empty() || !placeStandingCopy()) return false;
    // By default a task gets a low priority, does not run on battery and is ended after three days.
    const std::wstring xml =
        L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>"
        L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">"
        L"<Triggers><LogonTrigger><UserId>" + sid + L"</UserId></LogonTrigger></Triggers>"
        L"<Principals><Principal id=\"Author\"><UserId>" + sid + L"</UserId>"
        L"<LogonType>InteractiveToken</LogonType><RunLevel>HighestAvailable</RunLevel></Principal></Principals>"
        L"<Settings><MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>"
        L"<DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>"
        L"<StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>"
        L"<ExecutionTimeLimit>PT0S</ExecutionTimeLimit><Priority>5</Priority></Settings>"
        L"<Actions Context=\"Author\"><Exec><Command>" + standingExe() + L"</Command>"
        L"<Arguments>--tray</Arguments></Exec></Actions></Task>";
    const VARIANT none{};
    ComPtr<IRegisteredTask> task;
    if (FAILED(folder->RegisterTask(Text(kTaskName).value, Text(xml).value, TASK_CREATE_OR_UPDATE, none, none,
                                    TASK_LOGON_INTERACTIVE_TOKEN, none, &task))) return false;
    taskState = 1;
    return true;
}

void removeStandingCopy() {
    if (!fs::isCurrentProcessElevated()) return;
    setLoginTask(false);
    const auto target = standingExe();
    if (!target.empty() && !runsAsStandingCopy()) fs::removeAll(fs::parentPath(target));
}
} // namespace tv
