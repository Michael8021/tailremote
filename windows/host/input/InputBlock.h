#pragma once
#include <cstdint>

namespace tv {
// Windows drops input meant for a program with more rights, and SendInput still reports success.
// The values go to the web client.
enum class InputBlock : uint8_t {
    None = 0,
    AdminWindow = 1,   // The window in front runs with more rights than this process.
    SecureDesktop = 2, // A UAC prompt or the lock screen.
};
InputBlock inputBlock();
// While such a window is in front, no input arrives anywhere. Puts the desktop in front instead,
// on a thread of its own.
void leaveAdminWindow();
} // namespace tv
