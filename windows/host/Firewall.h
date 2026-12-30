#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace tv {

bool isOwnedFirewallRuleName(std::wstring_view name);
std::wstring formatDirectTcpLocalPorts(uint16_t port);
bool firewallLocalPortsMatch(std::wstring_view actual, std::wstring_view expected);

bool ensureFirewallRules(const std::wstring& programPath = {},
                         std::optional<uint16_t> directTcpPort = std::nullopt);
bool requestElevatedFirewallSync();
bool ensureAssistRule(bool mayPrompt);
// Only while it still belongs to this exe. Needs administrator rights.
bool removeAssistRule();
bool removeFirewallRules();

} // namespace tv
