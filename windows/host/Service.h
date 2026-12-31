#pragma once
#include <windows.h>
#include <atomic>
#include <string>

namespace tv {
struct ServiceChildExit {
    bool hasExitCode = false;
    DWORD exitCode = 0;
    std::string at;
};
enum class ServiceStartStatus {
    NotManaged,
    AlreadyRunning,
    Started,
    InProgress,
    Cancelled,
    Failed,
};
struct ServiceStartResult {
    ServiceStartStatus status = ServiceStartStatus::Failed;
    std::string error;
};
void wakeDisplay();
bool syncInputDesktop();
bool triggerRemoteSas();
bool serviceInstalled();
bool serviceManaged();
ServiceChildExit lastServiceChildExit();
int installService();
int uninstallService();
bool stopService();
int startService();
int requestStartService();
ServiceStartResult ensureServiceRunning(bool allowElevation, const std::atomic_bool* cancel = nullptr);
int runService();
// Starts an exe that only administrators can change as the system, at the desktop of this process.
bool launchAsSystem(const std::wstring& exe, const std::wstring& arguments);
int runLaunchService(DWORD session, const std::wstring& arguments);
}
