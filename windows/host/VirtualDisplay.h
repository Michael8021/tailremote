#pragma once
#include "media/VirtualDisplayPolicy.h"
#include <windows.h>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tv::vdd {

using policy::DriverState;

struct DriverSpec {
    std::string version;
    std::vector<std::string> urls;
    std::string sha256;
};

struct InstallResult {
    bool ok = false;
    bool cancelled = false;
    std::string error;
    std::string detail;
};

// Returns true if the URL uses HTTPS on an approved VDD mirror host.
bool isApprovedVddMirrorUrl(std::string_view url);

// Merges approved HTTPS mirror URLs from manifest JSON while keeping the pinned SHA-256 hash.
DriverSpec mergeRemoteDriverManifest(const DriverSpec& pinned, std::string_view manifestJson);

// Returns the compiled-in pinned driver specification.
DriverSpec pinnedDriverSpec();

// Returns pinned 26.12.3 spec for Windows x64,
// with approved HTTPS mirror URLs optionally updated from https://updates.tailremote.com/latest.json.
DriverSpec resolveDriverSpec();

// Queries the Virtual Display Driver (Root\MttVDD) device state.
DriverState queryDriverState();

// Returns true if the Virtual Display Driver (Root\MttVDD) device is installed (enabled or disabled).
bool isDriverInstalled();

// Returns true if the given GDI display device name (e.g. L"\\\\.\\DISPLAY2") belongs to MttVDD.
bool isVirtualOutput(const std::wstring& deviceName);

// Sends a command to \\.\pipe\MTTVirtualDisplayPipe (returns true if pipe responded).
bool sendPipeCommand(const std::wstring& command, std::string* response = nullptr);

// Writes C:\VirtualDisplayDriver\vdd_settings.xml with the requested monitor count and custom resolution.
bool writeSettingsXml(int monitorCount, int customWidth, int customHeight, std::string& error, int preferredHz = 0);

// Ensures virtual display exists at the requested dimensions (applying hiDPI 2x pixel dimensions when requested).
// Requires driver to be installed first.
bool setVirtualDisplay(int width, int height, bool hiDPI, std::string& error);

// Removes active virtual display (sets count=0 and reloads driver).
bool removeVirtualDisplay(std::string& error);

// With no screen at all, Windows shows its desktop at 640x480. Returns true if a virtual display would help:
// screens of other virtual display drivers count as screens, so that there is never one too many.
bool needsDisplay();

// Where this one, such as DISPLAY1, is on the desktop. Nothing when it is not in use.
std::optional<RECT> screenBounds(const std::string& id);

// Whether the screen Windows makes up when there is none is still there next to the virtual display.
bool hasPlaceholder();

// Makes the virtual display the only one when there is no other screen, so that nothing ends up out of sight.
void leadDesktop();

// Whether the virtual display was added because there was no screen, rather than by somebody.
bool isAutomatic();
void setAutomatic(bool automatic);

// Returns true if it was, and there is another screen by now.
bool isSpare();

// Uninstalling: takes the driver out of Windows again, if it was this app that put it there.
void removeOwnDriver();

// Returns true if the current process is elevated (Administrator or LocalSystem).
bool isProcessElevated();

// Silently downloads, verifies, and installs the driver in-process without UAC.
// Requires isProcessElevated() == true (e.g. when Remote unlock service is running).
InstallResult downloadAndInstallDriverSilent(int initialWidth, int initialHeight, bool createDisplay);

// Downloads driver zip (GitHub -> CF R2 fallback), verifies SHA-256 & Authenticode,
// and launches elevated `TailRemote.exe --install-vdd` via UAC.
InstallResult downloadAndInstallDriver(HWND parentHwnd,
                                       int initialWidth,
                                       int initialHeight,
                                       bool createDisplay,
                                       const std::function<void(const std::string&)>& onStage = nullptr);

// Elevated entry point for `TailRemote.exe --install-vdd <stageDir> <initialCount> <width> <height>`.
int runInstallVdd(const std::vector<std::wstring>& args);

} // namespace tv::vdd
