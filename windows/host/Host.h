#pragma once
#include <atomic>
#include <functional>
#include <string>
#include "../assist/SessionLink.h"
namespace tv {
// Remote assist: one loopback-only Direct listener with a given token, nothing persisted.
struct AssistOptions {
    std::string token;
    assist::OpenLink openLink;
    std::function<void(int)> listening;
    std::function<void(bool)> sessionsChanged;
};
// Explicit fixture options are honored only by serve(test=true).
struct HostTestOptions {
    int port = 0;
    std::wstring webDirOverride;
    std::wstring transferDirectory;
    std::wstring localKeyPath;
    std::function<void(int)> listening;
    const AssistOptions* assist = nullptr;
};
bool serve(bool test, std::atomic_bool& quitting, void* fixtureWindow = nullptr, const char* testOutput = nullptr,
           const HostTestOptions* options = nullptr, std::string* errOut = nullptr);
}
