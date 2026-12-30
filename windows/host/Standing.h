#pragma once
#include <cstdint>
#include <string>

// Fork: what lets the single exe start by itself. It runs with administrator rights, or as the system with
// remote unlock, while anybody may replace a file in the Downloads folder. So what starts by itself is a
// copy in a folder of its own that only administrators can write to: the standing copy.
namespace tv {
std::wstring standingExe();
bool runsAsStandingCopy();
// An installed TailRemote has the same settings, service and names, and starts by itself on its own.
bool installedBesides();
uint64_t fileVersion(const std::wstring& path);
// Puts this exe there, unless the one there is as new.
bool placeStandingCopy();
// Brings the standing copy, and the service that runs it, to the version of this exe.
void refreshStandingCopy();
// Windows skips programs that ask for administrator rights in the Run key, so this is a scheduled task.
bool loginTask();
bool setLoginTask(bool on);
// The task and the copy, except the exe that is running.
void removeStandingCopy();
}
