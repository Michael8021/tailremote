// A window of a program with more rights takes all remote input. The parent shows one; the child,
// started with a normal user's rights, has to notice it and get the input back.
#include "input/InputBlock.h"
#include <windows.h>
#include <sddl.h>
#include <cstdio>

namespace {
int fail(const char* what) {
    std::fprintf(stderr, "FAILED: %s (error %lu)\n", what, GetLastError());
    return 1;
}

bool cursorMoves() {
    POINT before{}, after{};
    SetLastError(0);
    if (!GetCursorPos(&before)) return false;
    INPUT move{};
    move.type = INPUT_MOUSE;
    move.mi.dx = before.x > 100 ? -40 : 40;
    move.mi.dwFlags = MOUSEEVENTF_MOVE;
    SendInput(1, &move, sizeof(move));
    Sleep(100);
    GetCursorPos(&after);
    return before.x != after.x;
}

int child() {
    if (tv::inputBlock() != tv::InputBlock::AdminWindow) return fail("the window was not noticed");
    if (cursorMoves()) return fail("the window does not block input, so this proves nothing");
    tv::leaveAdminWindow();
    for (int i = 0; i < 50 && tv::inputBlock() != tv::InputBlock::None; ++i) Sleep(100);
    Sleep(1500); // The front must stay free of it, also once the desktop had its turn.
    if (tv::inputBlock() != tv::InputBlock::None) return fail("the window is still in front");
    if (!cursorMoves()) return fail("the cursor still does not move");
    std::puts("input came back");
    return 0;
}

HANDLE startWithNormalRights() {
    HANDLE own = nullptr, token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &own) ||
        !DuplicateTokenEx(own, TOKEN_ALL_ACCESS, nullptr, SecurityImpersonation, TokenPrimary, &token)) return nullptr;
    PSID medium = nullptr;
    if (!ConvertStringSidToSidW(L"S-1-16-8192", &medium)) return nullptr;
    TOKEN_MANDATORY_LABEL label{{medium, SE_GROUP_INTEGRITY}};
    if (!SetTokenInformation(token, TokenIntegrityLevel, &label, sizeof(label) + GetLengthSid(medium))) return nullptr;
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    wchar_t command[] = L"test --child";
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessAsUserW(token, self, command, nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) return nullptr;
    CloseHandle(pi.hThread);
    return pi.hProcess;
}
} // namespace

int main(int argc, char**) {
    if (argc > 1) return child();
    if (tv::inputBlock() == tv::InputBlock::SecureDesktop) {
        std::puts("skipped: no desktop");
        return 0;
    }
    HWND window = CreateWindowExW(0, L"STATIC", L"More rights", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                  100, 100, 400, 300, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!window) return fail("no window");
    for (int i = 0; i < 5 && GetForegroundWindow() != window; ++i) {
        ShowWindow(window, SW_MINIMIZE);
        ShowWindow(window, SW_RESTORE);
        SetForegroundWindow(window);
        Sleep(200);
    }
    if (GetForegroundWindow() != window) return fail("the window did not come to the front");
    HANDLE process = startWithNormalRights();
    if (!process) return fail("the child did not start");
    const ULONGLONG deadline = GetTickCount64() + 30000;
    while (MsgWaitForMultipleObjects(1, &process, FALSE, 100, QS_ALLINPUT) != WAIT_OBJECT_0) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        if (GetTickCount64() > deadline) return fail("the child hangs");
    }
    DWORD code = 1;
    GetExitCodeProcess(process, &code);
    return static_cast<int>(code);
}
