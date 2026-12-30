#include "input/InputBlock.h"
#include <windows.h>
#include <atomic>
#include <thread>

namespace tv {
namespace {
// 0 when it cannot be read.
DWORD integrityLevel(HANDLE process) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return 0;
    alignas(TOKEN_MANDATORY_LABEL) BYTE buffer[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE];
    DWORD size = 0, level = 0;
    if (GetTokenInformation(token, TokenIntegrityLevel, buffer, sizeof(buffer), &size)) {
        PSID sid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buffer)->Label.Sid;
        level = *GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1u);
    }
    CloseHandle(token);
    return level;
}

void pumpFor(DWORD ms) {
    const ULONGLONG deadline = GetTickCount64() + ms;
    do {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        Sleep(10);
    } while (GetTickCount64() < deadline);
}

void putDesktopInFront() {
    static constexpr wchar_t kClass[] = L"TailRemote.Focus";
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = instance;
    wc.lpszClassName = kClass;
    RegisterClassW(&wc);
    HWND window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_LAYERED, kClass, L"", WS_POPUP | WS_MINIMIZEBOX,
                                  0, 0, 1, 1, nullptr, nullptr, instance, nullptr);
    if (!window) return;
    SetLayeredWindowAttributes(window, 0, 0, LWA_ALPHA);
    // SetForegroundWindow is refused here, but restoring a minimized window does take the front.
    const auto takeFront = [window] {
        for (int attempt = 0; attempt < 3 && GetForegroundWindow() != window; ++attempt) {
            ShowWindow(window, SW_MINIMIZE);
            pumpFor(100);
            ShowWindow(window, SW_RESTORE);
            pumpFor(200);
        }
        return GetForegroundWindow() == window;
    };
    // Hand it on before closing, or Windows returns to the window that was in front before.
    if (takeFront()) {
        const HWND desktop = GetShellWindow();
        if (desktop) SetForegroundWindow(desktop);
        pumpFor(100);
        // A desktop with more rights is no better. Stay in front, unseen, until somebody picks a window.
        if (inputBlock() != InputBlock::None) takeFront();
        while (GetForegroundWindow() == window) pumpFor(100);
    }
    DestroyWindow(window);
}
} // namespace

InputBlock inputBlock() {
    HDESK desktop = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!desktop) return GetLastError() == ERROR_ACCESS_DENIED ? InputBlock::SecureDesktop : InputBlock::None;
    CloseDesktop(desktop);
    static const DWORD own = integrityLevel(GetCurrentProcess());
    if (own >= DWORD(SECURITY_MANDATORY_SYSTEM_RID)) return InputBlock::None; // Remote unlock: nothing is out of reach.
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    HANDLE process = pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr;
    if (!process) return InputBlock::None;
    const DWORD front = integrityLevel(process);
    CloseHandle(process);
    return own && front > own ? InputBlock::AdminWindow : InputBlock::None;
}

void leaveAdminWindow() {
    static std::atomic_bool running{false};
    if (running.exchange(true)) return;
    std::thread([] {
        putDesktopInFront();
        running = false;
    }).detach();
}
} // namespace tv
