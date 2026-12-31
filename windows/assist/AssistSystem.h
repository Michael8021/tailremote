#pragma once
#include "AssistController.h"
#include <string>

namespace tv::assist {

// The host of a session, in this process.
std::unique_ptr<SessionHost> startHost(const Endpoint& server, std::string key, std::function<void(int)> ready,
                                       std::function<void(bool)> sessions);
// The same in a process of its own that runs as the system while the session lasts, as only the system can answer
// Windows when it asks whether to allow a change. Nothing when this process is no administrator, or already the system.
std::unique_ptr<SessionHost> startSystemHost(const Endpoint& server, const std::string& key, std::function<void(int)> ready,
                                             std::function<void(bool)> sessions);
// That process. It ends with the one that started it.
int runSystemHost(const std::wstring& pipe);

} // namespace tv::assist
