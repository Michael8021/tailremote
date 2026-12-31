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
bool isSingleExe(const std::wstring& path);
// Puts this exe in the place of another one, which may still be ending.
bool replaceExe(const std::wstring& target);
// A browser saves a new download next to the old one, as "TailRemote (1).exe". Deletes those there that
// are not newer and takes the plain name. Returns the exe to start instead of this one, if it was renamed.
std::wstring replaceOlderDownloads();
// Puts this exe there, unless the one there is as new.
bool placeStandingCopy();
// The exe to run with system rights for one assist session: this one where only administrators can write, or else a
// copy in a folder of its own, which removeSessionCopy() takes away again.
std::wstring placeSessionCopy();
void removeSessionCopy();
// Brings the standing copy, and the service that runs it, to the version of this exe.
void refreshStandingCopy();
// The Run key cannot give a program administrator rights, so this is a scheduled task. The installed app
// starts from where it is, as only administrators can write there.
bool loginTask();
// Starts the app the way it starts at login: with administrator rights, and without a prompt.
bool runLoginTask();
bool setLoginTask(bool on);
// The task and the copy, except the exe that is running.
void removeStandingCopy();
}
