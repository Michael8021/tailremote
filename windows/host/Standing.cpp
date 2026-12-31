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

ComPtr<IRegisteredTask> enabledTask() {
    ComPtr<IRegisteredTask> task;
    VARIANT_BOOL enabled = VARIANT_FALSE;
    auto folder = taskFolder();
    if (!folder || FAILED(folder->GetTask(Text(kTaskName).value, &task)) ||
        FAILED(task->get_Enabled(&enabled)) || enabled == VARIANT_FALSE) return {};
    return task;
}

bool readLoginTask() {
    ComScope com;
    return enabledTask() != nullptr;
}

std::wstring xmlText(const std::wstring& s) {
    std::wstring out;
    for (const wchar_t c : s) {
        if (c == L'&') out += L"&amp;";
        else if (c == L'<') out += L"&lt;";
        else out.push_back(c);
    }
    return out;
}

// The new file belongs to the folder it is in, and not to the internet it came from.
bool copySelf(const std::wstring& target) {
    DeleteFileW(target.c_str());
    if (!CopyFileW(executablePath().c_str(), target.c_str(), TRUE)) return false;
    DeleteFileW((target + L":Zone.Identifier").c_str());
    return true;
}

// A process that was just told to end holds its file for a moment.
bool moveOver(const std::wstring& from, const std::wstring& to) {
    for (int i = 0; i < 100; ++i) {
        if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
        Sleep(100);
    }
    DeleteFileW(from.c_str());
    return false;
}

// "TailRemote.exe" or "TailRemote (1).exe"; what people named themselves is theirs.
bool isDownloadName(const std::wstring& name) {
    constexpr std::wstring_view start = L"TailRemote", end = L".exe";
    if (name.size() < start.size() + end.size() || _wcsnicmp(name.c_str(), start.data(), start.size()) != 0 ||
        _wcsicmp(name.c_str() + name.size() - end.size(), end.data()) != 0) return false;
    const auto number = name.substr(start.size(), name.size() - start.size() - end.size());
    return number.empty() || (number.size() > 3 && number.starts_with(L" (") && number.back() == L')' &&
                              number.find_first_not_of(L"0123456789", 2) == number.size() - 1);
}

// The panel asks every two seconds. With remote unlock the window and the host are two processes, and
// either may change the task, so what was read does not count for long.
std::atomic_int taskState = -1;
std::atomic<ULONGLONG> taskReadAt = 0;
void rememberTask(bool on) {
    taskState = on;
    taskReadAt = GetTickCount64();
}
} // namespace

namespace {
std::wstring inProgramFiles(const wchar_t* folder) {
    PWSTR base = nullptr;
    std::wstring path;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &base)) && base)
        path = fs::join(fs::join(base, folder), L"TailRemote.exe");
    CoTaskMemFree(base);
    return path;
}

bool copyProtected(const std::wstring& target) {
    if (!fs::ensureProtectedDirectory(fs::parentPath(target), fs::kProtectedInstallDirSddl)) return false;
    const auto fresh = target + L".new";
    return copySelf(fresh) && fs::applyProtectedInstallSecurity(fresh, false) && moveOver(fresh, target);
}
} // namespace

std::wstring standingExe() { return inProgramFiles(L"TailRemote Single"); }

std::wstring placeSessionCopy() {
    const auto own = executablePath();
    if (own.empty() || !fs::isCurrentProcessElevated()) return {};
    if (fs::isTrustedServiceExecutable(own)) return own;
    const auto target = inProgramFiles(L"TailRemote Assist");
    return !target.empty() && copyProtected(target) && fs::isTrustedServiceExecutable(target) ? target : std::wstring{};
}

void removeSessionCopy() {
    const auto target = inProgramFiles(L"TailRemote Assist");
    if (target.empty() || !fs::isCurrentProcessElevated() || !fs::exists(fs::parentPath(target))) return;
    for (int i = 0; i < 50 && !DeleteFileW(target.c_str()) && fs::exists(target); ++i) Sleep(100); // It has only just ended.
    fs::removeAll(fs::parentPath(target));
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
    if (fs::exists(target) && fileVersion(target) >= fileVersion(own)) return fs::isTrustedServiceExecutable(target);
    return copyProtected(target);
}

bool isSingleExe(const std::wstring& path) {
    HMODULE image = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (!image) return false;
    const bool single = FindResourceW(image, L"WEB_INDEX_HTML", RT_RCDATA) != nullptr;
    FreeLibrary(image);
    return single;
}

bool replaceExe(const std::wstring& target) {
    const auto fresh = target + L".new";
    return copySelf(fresh) && moveOver(fresh, target);
}

std::wstring replaceOlderDownloads() {
    const auto own = executablePath();
    const auto dir = fs::parentPath(own);
    const auto version = fileVersion(own);
    if (!version || runsAsStandingCopy() || !isDownloadName(fs::filename(own))) return {};
    std::vector<std::wstring> older;
    fs::forEachDirEntry(dir, [&](const fs::DirEntry& entry) {
        const auto path = fs::join(dir, entry.name);
        if (entry.isRegularFile() && isDownloadName(entry.name) && _wcsicmp(path.c_str(), own.c_str()) != 0 &&
            isSingleExe(path) && fileVersion(path) && fileVersion(path) <= version) older.push_back(path);
        return true;
    });
    if (older.empty()) return {};
    for (const auto& path : older) {
        for (int i = 0; i < 30 && !DeleteFileW(path.c_str()) && fileVersion(path) < version; ++i) Sleep(100);
    }
    const auto plain = fs::join(dir, L"TailRemote.exe");
    // Windows lets a running program be renamed, but it goes on under its old path.
    return !fs::exists(plain) && MoveFileW(own.c_str(), plain.c_str()) ? plain : std::wstring{};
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
    if (taskState < 0 || GetTickCount64() - taskReadAt > 10000) rememberTask(readLoginTask());
    return taskState == 1;
}

bool runLoginTask() {
    ComScope com;
    const auto task = enabledTask();
    const VARIANT none{};
    ComPtr<IRunningTask> running;
    return task && SUCCEEDED(task->Run(none, &running));
}

bool setLoginTask(bool on) {
    ComScope com;
    auto folder = taskFolder();
    if (!folder) return false;
    if (!on) {
        const HRESULT hr = folder->DeleteTask(Text(kTaskName).value, 0);
        if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) return false;
        rememberTask(false);
        return true;
    }
    const auto sid = personSid();
    const auto exe = isSingleExe() ? standingExe() : executablePath();
    if (sid.empty() || !(isSingleExe() ? placeStandingCopy() : fs::isTrustedServiceExecutable(exe))) return false;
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
        L"<Actions Context=\"Author\"><Exec><Command>" + xmlText(exe) + L"</Command>"
        L"<Arguments>--tray</Arguments></Exec></Actions></Task>";
    const VARIANT none{};
    ComPtr<IRegisteredTask> task;
    if (FAILED(folder->RegisterTask(Text(kTaskName).value, Text(xml).value, TASK_CREATE_OR_UPDATE, none, none,
                                    TASK_LOGON_INTERACTIVE_TOKEN, none, &task))) return false;
    rememberTask(true);
    return true;
}

void removeStandingCopy() {
    if (!fs::isCurrentProcessElevated()) return;
    setLoginTask(false);
    const auto target = standingExe();
    if (!target.empty() && !runsAsStandingCopy()) fs::removeAll(fs::parentPath(target));
}
} // namespace tv
