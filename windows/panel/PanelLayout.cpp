#include "PanelState.h"
#include "Standing.h"

namespace panel_ui {

void invalidateControl(int id) {
    if (!window || id < 0 || id >= int(controls.size()))
        return;
    InvalidateRect(window, &controls[id].rect, FALSE);
}

static void showIfChanged(int id, bool show) {
    if (controls[id].visible != show) {
        controls[id].visible = show;
        invalidateControl(id);
    }
}

static void enableIfChanged(int id, bool enable) {
    if (controls[id].enabled != enable) {
        controls[id].enabled = enable;
        invalidateControl(id);
    }
}

RECT controlScreenRect(int id) {
    RECT r = controls[id].rect;
    MapWindowPoints(window, nullptr, reinterpret_cast<POINT *>(&r), 2);
    return r;
}

std::string utf8(const std::wstring &w) { return tv::i18n::toUtf8(w); }
std::wstring T(tv::i18n::Key k) { return tv::i18n::tr(model.language, k); }
void colors() { initThemeColors(); }
void readScale() { readTextScale(); }
RECT box(int x, int y, int w, int h) { return {px(x), px(y), px(x + w), px(y + h)}; }

void put(int id, int x, int y, int w, int h) {
    controls[id].rect = box(x, y, w, h);
}
void putScrollable(int id, int x, int y, int w, int h) {
    put(id, x, y, w, h);
    controls[id].scrollable = true;
    OffsetRect(&controls[id].rect, 0, -scrollY);
}
void set(int id, const std::wstring &s) {
    if (controls[id].text != s) {
        controls[id].text = s;
        invalidateControl(id);
    }
}

std::wstring getText(HWND h) {
    int len = GetWindowTextLengthW(h);
    if (len <= 0)
        return {};
    std::wstring s(len + 1, L'\0');
    GetWindowTextW(h, s.data(), len + 1);
    s.resize(wcslen(s.c_str()));
    return s;
}

ShareTab loadShareTab() {
    if (panel::isIsolated())
        return ShareTab::Tailscale;
    wchar_t buf[32]{};
    DWORD sz = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\TailRemote", L"ShareTab", RRF_RT_REG_SZ, nullptr, buf, &sz) ==
            ERROR_SUCCESS &&
        _wcsicmp(buf, L"direct") == 0)
        return ShareTab::Direct;
    if (tv::assist::configured() && _wcsicmp(buf, L"assist") == 0)
        return ShareTab::Assist;
    return ShareTab::Tailscale;
}

void saveShareTab(ShareTab tab) {
    if (panel::isIsolated())
        return;
    const wchar_t *val = tab == ShareTab::Assist ? L"assist" : tab == ShareTab::Direct ? L"direct" : L"tailscale";
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\TailRemote", L"ShareTab", REG_SZ, val,
                    DWORD((wcslen(val) + 1) * sizeof(wchar_t)));
}


bool isTailscaleHttpsRequired() {
    return model.url.empty() && model.networkError.find(L"login.tailscale.com/admin/dns") != std::wstring::npos;
}

static bool isTailscaleNotInstalled() {
    return model.url.empty() &&
           (model.networkError == L"Tailscale isn't installed." ||
            model.networkError == L"Tailscale isn\u2019t installed." ||
            model.networkError == L"Install Tailscale for Windows");
}

static int visibleClientWidthDip() {
    if (window && dpi > 0 && textScale > 0) {
        RECT r{};
        if (GetClientRect(window, &r) && r.right > 0)
            return MulDiv(r.right, 9600, dpi * textScale);
    }
    return width;
}

static int tsVisibleRightEdgeDip() {
    return std::min(width - 36, visibleClientWidthDip() - 20);
}

struct TsLinkLayout {
    bool wrapped = false;
    int prefixW = 0;
    int linkX = 88;
    int linkYOffset = 36;
    int linkW = 0;
    int linkH = 18;
    int hintW = 0;
    int hintH = 18;
};

static TsLinkLayout computeTsLinkLayout() {
    TsLinkLayout out{};
    float scaleF = float(dpi * textScale) / 9600.0f;
    if (!isTailscaleNotInstalled() || !fmtRegular || scaleF <= 0.0f)
        return out;
    int rightEdge = tsVisibleRightEdgeDip();
    int availDip = std::max(24, rightEdge - 88);
    int prefixDip = int(std::ceil(measureTextWidth(controls[HintLabel].text, fmtRegular.Get()) / scaleF));
    int prefixSpaceDip = int(std::ceil(measureTextWidth(controls[HintLabel].text + L" ", fmtRegular.Get()) / scaleF));
    if (prefixSpaceDip <= prefixDip)
        prefixSpaceDip = prefixDip + 4;
    int linkDip = std::max(24, int(std::ceil(measureTextWidth(controls[TsGetTailscale].text, fmtRegular.Get()) / scaleF))) + 2;
    if (prefixSpaceDip + linkDip <= availDip) {
        out.wrapped = false;
        out.hintW = prefixDip + 2;
        out.hintH = 18;
        out.linkX = 88 + prefixSpaceDip;
        out.linkYOffset = 36;
        out.linkW = linkDip;
        out.linkH = 18;
    } else {
        out.wrapped = true;
        out.hintW = availDip;
        if (prefixDip > availDip) {
            float wrappedHintH = measureWrappedTextHeight(controls[HintLabel].text, fmtRegular.Get(), pxf(float(availDip))) / scaleF;
            out.hintH = std::max(18, int(std::ceil(wrappedHintH)) + 2);
        } else {
            out.hintH = 18;
        }
        out.linkX = (88 + linkDip <= rightEdge) ? 88 : 36;
        out.linkYOffset = 36 + out.hintH + 2;
        int linkMaxW = std::max(24, rightEdge - out.linkX);
        out.linkW = std::min(linkDip, linkMaxW);
        if (linkDip > linkMaxW) {
            float wrappedH = measureWrappedTextHeight(controls[TsGetTailscale].text, fmtRegular.Get(), pxf(float(linkMaxW))) / scaleF;
            out.linkH = std::max(18, int(std::ceil(wrappedH)) + 2);
        } else {
            out.linkH = 18;
        }
    }
    return out;
}

bool isTailscaleUnexpectedError() {
    if (!model.url.empty() || model.networkError.empty() || isTailscaleHttpsRequired())
        return false;
    return !isTailscaleNotInstalled() &&
           model.networkError != L"Connect to Tailscale" &&
           model.networkError != L"Tailscale is reconnecting...";
}

std::wstring assistText(tv::assist::Text id) { return tv::assist::text(model.language, id); }

bool assistWaiting() {
    const auto &s = model.assistState;
    return s == "connecting" || s == "code" || s == "starting";
}

// Header segments: centered, or squeezed between the status pill and window buttons at large text sizes.
RECT segmentDip() {
    const int tabs = tv::assist::configured() ? 3 : 2;
    int w = 88 * tabs + 2;
    int x = (width - w) / 2;
    if (tabs == 3 && x + w > width - 88) {
        x = 94;
        w = std::max(tabs * 40 + 2, width - 88 - x);
    }
    return {x, 11, x + w, 37};
}

struct AssistLayout {
    int titleW = 0, titleH = 0, primaryW = 0, secondaryW = 0;
    bool stacked = false;
};

static AssistLayout computeAssistLayout() {
    AssistLayout out;
    const float scaleF = float(dpi * textScale) / 9600.0f;
    const auto measure = [&](int id, IDWriteTextFormat *fmt) {
        return int(std::ceil(measureTextWidth(controls[id].text, fmt) / scaleF));
    };
    const bool code = model.assistState == "code";
    out.titleW = measure(AssistTitle, code ? fmtCode.Get() : fmtHost.Get()) + 4;
    out.titleH = code ? 38 : 21;
    if (controls[AssistPrimary].visible)
        out.primaryW = std::max(88, measure(AssistPrimary, fmtSemiBold.Get()) + (assistCopied ? 48 : 32));
    if (controls[AssistSecondary].visible)
        out.secondaryW = std::max(72, measure(AssistSecondary, fmtSemiBold.Get()) + 32);
    const int gap = out.primaryW && out.secondaryW ? 8 : 0;
    out.stacked = out.titleW + 12 + out.primaryW + gap + out.secondaryW > width - 72;
    return out;
}

float desiredCardHeight() {
    if (shareTab == ShareTab::Assist)
        return computeAssistLayout().stacked ? 114.0f : 72.0f;
    if (shareTab == ShareTab::Tailscale) {
        if (!model.url.empty())
            return 120.0f;
        if (isTailscaleNotInstalled()) {
            TsLinkLayout l = computeTsLinkLayout();
            return l.wrapped ? std::max(90.0f, float(l.linkYOffset + l.linkH + 16)) : 72.0f;
        }
        return (isTailscaleHttpsRequired() || isTailscaleUnexpectedError()) ? 114.0f : 72.0f;
    }
    if (model.directEnabled)
        return model.directError.empty() ? 182.0f : 224.0f;
    return model.directError.empty() ? 72.0f : 114.0f;
}

void fitWindowHeight() {
    if (!window || IsIconic(window))
        return;
    RECT outer{}, client{};
    GetWindowRect(window, &outer);
    GetClientRect(window, &client);
    int curOuterH = outer.bottom - outer.top;
    int curOuterW = outer.right - outer.left;
    int curClientH = client.bottom - client.top;
    int frameY = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);

    MONITORINFO mi{sizeof mi};
    RECT work{0, 0, 1920, 1080};
    if (GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &mi))
        work = mi.rcWork;
    int workH = std::max(1, int(work.bottom - work.top));
    int minClientPx = px(kMinH);
    int maxAutoPx = std::min(px(kMaxAutoH), std::max(minClientPx, workH - frameY - px(48)));

    int desiredClientDip = 82 + int(std::round(desiredCardHeight())) + 44 + devicesCardHeight() + 18 + kFooterH;
    int targetClientPx = std::clamp(px(desiredClientDip), minClientPx, maxAutoPx);
    if (userResized && targetClientPx < curClientH)
        return;

    int targetOuterPx = targetClientPx + frameY;
    int newTop = outer.top;
    if (newTop + targetOuterPx > work.bottom)
        newTop = std::max<int>(work.top, work.bottom - targetOuterPx);
    if (std::abs(targetOuterPx - curOuterH) < 2 && newTop == outer.top)
        return;
    UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | (newTop == outer.top ? SWP_NOMOVE : 0);
    SetWindowPos(window, nullptr, outer.left, newTop, curOuterW, targetOuterPx, flags);
}

void startCardAnimation() {
    if (targetCardH != desiredCardHeight()) {
        targetCardH = desiredCardHeight();
        fitWindowHeight();
        layout();
    }
    float targetT = model.directEnabled ? 1.0f : 0.0f;
    bool needAnim = std::fabs(tabAnim - float(shareTab)) >= 0.01f || std::fabs(targetCardH - currentCardH) >= 0.5f || std::fabs(targetT - toggleAnim) >= 0.01f;
    if (window && needAnim) {
        if (animQpcFreq.QuadPart == 0)
            QueryPerformanceFrequency(&animQpcFreq);
        QueryPerformanceCounter(&animLastQpc);
        SetTimer(window, 7, 8, nullptr);
    } else {
        currentCardH = targetCardH;
        toggleAnim = targetT;
        if (window)
            KillTimer(window, 7);
    }
}

bool compact() { return width < 448; }
int deviceTop() { return 82 + int(std::round(currentCardH)) + 44; }
int devicesCardHeight() {
    if (peers.empty())
        return 56;
    return int(peers.size()) * kRowH + 2;
}
int totalContentHeight() {
    // Content spans from y = kHeaderH to bottom of My Devices card + 16dip bottom padding.
    return (deviceTop() + devicesCardHeight() + 16) - kHeaderH;
}
int maxContentScroll() {
    int viewH = std::max(1, height - kHeaderH - kFooterH);
    return std::max(0, px(totalContentHeight()) - px(viewH));
}

void layoutDevices() {
    putScrollable(PeersTitle, 22, deviceTop() - 26, width - 44, 20);
    for (size_t i = 0; i < peers.size(); ++i)
        putScrollable(FirstPeer + int(i), 21, deviceTop() + 1 + int(i) * kRowH, width - 42, kRowH);
    putScrollable(EmptyLabel, 36, deviceTop() + 12, width - 72, 32);
}

void layout() {
    RECT r{};
    GetClientRect(window, &r);
    width = std::max(360, MulDiv(r.right, 9600, dpi * textScale));
    height = std::max(380, MulDiv(r.bottom, 9600, dpi * textScale));
    scrollY = std::clamp(scrollY, 0, maxContentScroll());

    // Fixed header: Left status | Center segmented tabs | Right minimize & close
    constexpr int kSegH = 26;
    constexpr int statusX = 16;
    const RECT seg = segmentDip();
    const int segX = seg.left;
    const int tabStep = (seg.right - seg.left - 2) / (tv::assist::configured() ? 3 : 2);
    float stateTw = measureTextWidth(controls[StatusLabel].text, fmtSemiBold.Get()) / (float(dpi * textScale) / 9600.0f);
    int maxStateW = std::max(68, segX - statusX - 10);
    int statePillW = std::clamp(int(std::ceil(stateTw)) + 34, 68, std::min(compact() ? 104 : 124, maxStateW));
    put(StatusLabel, statusX, 12, statePillW, 25);
    put(TabTailscale, segX + 2, 13, tabStep - 2, kSegH - 4);
    put(TabDirect, segX + 2 + tabStep, 13, tabStep - 2, kSegH - 4);
    put(TabAssist, segX + 2 + 2 * tabStep, 13, tabStep - 2, kSegH - 4);
    put(WinMinBtn, width - 82, 8, 36, 32);
    put(WinCloseBtn, width - 44, 8, 36, 32);

    // Scrollable middle content (Share This PC + My Devices)
    putScrollable(SectionLabel, 22, 54, width - 44, 20);

    // Tailscale card controls (card x = 20..width-20, h = 120; QR = 88x88 with exact 16dip top/bottom/right)
    int cardTop = 82;
    int textWidth = width - ((!model.url.empty() && !compact()) ? 226 : 124);
    putScrollable(HostLabel, 88, cardTop + 14, textWidth, 21);
    putScrollable(HintLabel, 88, cardTop + 36, textWidth, 18);
    putScrollable(Copy, 36, cardTop + 69, 116, 34);
    putScrollable(QR, width - 36 - 88, cardTop + 16, 88, 88);
    {
        float scaleF = float(dpi * textScale) / 9600.0f;
        for (int id : {TsOpenConsole, TsCopyAiBtn}) {
            int buttonW = std::clamp(
                int(std::ceil(measureTextWidth(controls[id].text, fmtSemiBold.Get()) / scaleF)) + 36, 116,
                std::max(116, width - 72));
            putScrollable(id, 36, cardTop + 68, buttonW, 32);
        }
        if (isTailscaleNotInstalled() && fmtRegular) {
            TsLinkLayout l = computeTsLinkLayout();
            putScrollable(HintLabel, 88, cardTop + 36, l.hintW, l.hintH);
            putScrollable(TsGetTailscale, l.linkX, cardTop + l.linkYOffset, l.linkW, l.linkH);
        } else {
            putScrollable(TsGetTailscale, 0, 0, 0, 0);
        }
    }

    // Direct Network inline card controls (top-right toggle pinned at cardTop + 22)
    float dirTitleW = std::min(float(width - 190), measureTextWidth(controls[DirectTitle].text, fmtHost.Get()) /
                                                       (float(dpi * textScale) / 9600.0f) + 6.0f);
    int dirTitleDip = std::max(40, int(std::ceil(dirTitleW)));
    const int dirErrShift = model.directError.empty() ? 0 : 42;
    putScrollable(DirectTitle, 36, cardTop + 14, dirTitleDip, 21);
    putScrollable(DirPortPill, 36 + dirTitleDip + 6, cardTop + 14, 58, 20);
    putScrollable(DirToggle, width - 36 - 38, cardTop + 22, 38, 22);
    putScrollable(DirectSubtitle, 36, cardTop + 37, width - 122, 18);
    {
        float scaleF = float(dpi * textScale) / 9600.0f;
        int dirAiW = std::clamp(
            int(std::ceil(measureTextWidth(controls[DirCopyAiBtn].text, fmtSemiBold.Get()) / scaleF)) + 36, 116,
            std::max(116, width - 72));
        putScrollable(DirCopyAiBtn, 36, cardTop + 68, dirAiW, 30);
    }
    putScrollable(DirAddrCombo, 36, cardTop + 88 + dirErrShift, std::min(220, width - 170), 28);
    putScrollable(NoInterface, 36, cardTop + 92 + dirErrShift, std::min(260, width - 160), 20);
    putScrollable(DirCopyBtn, 36, cardTop + 127 + dirErrShift, 116, 30);
    putScrollable(DirResetBtn, 160, cardTop + 127 + dirErrShift, 34, 30);
    putScrollable(DirQrBtn, width - 36 - 88, cardTop + 78 + dirErrShift, 88, 88);

    {
        const AssistLayout a = computeAssistLayout();
        const int buttonY = cardTop + (a.stacked ? 64 : 19);
        const int gap = a.secondaryW ? 8 : 0;
        const int secondaryX = a.stacked ? 36 : width - 36 - a.primaryW - (a.primaryW ? gap : 0) - a.secondaryW;
        const int primaryX = a.stacked ? 36 + a.secondaryW + gap : width - 36 - a.primaryW;
        const int titleY = cardTop + (a.stacked ? 10 + (38 - a.titleH) / 2 : (72 - a.titleH) / 2);
        putScrollable(AssistTitle, 36, titleY, std::min(a.titleW, width - 72), a.titleH);
        putScrollable(AssistSecondary, secondaryX, buttonY, a.secondaryW, 34);
        putScrollable(AssistPrimary, primaryX, buttonY, a.primaryW, 34);
    }

    layoutDevices();

    // Fixed footer: measure checkbox widths dynamically for right alignment.
    float scaleF = float(dpi * textScale) / 9600.0f;
    int loginW = std::clamp(int(std::ceil(measureTextWidth(controls[Login].text, fmtRegular.Get()) / scaleF)) + 23, 68, 150);
    int unlockW =
        std::clamp(int(std::ceil(measureTextWidth(controls[RemoteUnlock].text, fmtRegular.Get()) / scaleF)) + 23, 68, 150);
    int gap = 16;
    int loginX = width - 20 - loginW;
    int unlockX = controls[Login].visible ? loginX - gap - unlockW : width - 20 - unlockW;
    const bool footerIconMode = dialogs.updateApplyBusy || model.updateState != "idle";
    int verW = footerIconMode
        ? 26
        : std::clamp(int(std::ceil(measureTextWidth(controls[FooterVersion].text, fmtMono ? fmtMono.Get() : fmtSmall.Get()) / scaleF)) + 16,
                     48, std::max(48, unlockX - 32));
    put(FooterVersion, 20, height - 35, verW, 24);
    put(RemoteUnlock, unlockX, height - 35, unlockW, 24);
    put(Login, loginX, height - 35, loginW, 24);

    for (int id : {RemoteUnlock, DirPortPill, DirResetBtn, FooterVersion}) {
        TOOLINFOW tool{sizeof tool};
        tool.hwnd = window;
        tool.uId = id;
        if (controls[id].visible) {
            tool.rect = controls[id].rect;
            if (controls[id].scrollable) {
                RECT middle{0, px(kHeaderH), r.right, px(height - kFooterH)};
                IntersectRect(&tool.rect, &controls[id].rect, &middle);
            }
        }
        SendMessageW(tooltipHwnd, TTM_NEWTOOLRECTW, 0, LPARAM(&tool));
    }
    InvalidateRect(window, nullptr, FALSE);
}

void fonts() {
    initThemeFonts();
}

namespace {
struct RenderCache {
    bool initialized = false;
    std::string language;
    std::wstring tailscaleQrUrl;
    ShareTab shareTab = ShareTab::Tailscale;
    bool tsActive = false;
    bool dirActive = false;
    bool directError = false;
    bool directEnabled = false;
    bool errHint = false;
    bool httpsReq = false;
    bool tsNotInstalled = false;
    bool tsUnexpected = false;
    bool footerIcon = false;
    std::string updateState;
    double updateProgress = 0.0;
    std::wstring footerTooltip;
    bool login = false;
    bool remoteUnlock = false;
    bool fastPoll = false;
    size_t peerCount = 0;
    bool tsAiCopied = false;
    bool dirAiCopied = false;
    std::string assistState;
    bool assistCopied = false;
};
RenderCache renderCache{};
} // namespace

void resetRenderCache() {
    renderCache = {};
}

void updateTooltipText(int target, const std::wstring &tipText) {
    if (!tooltipHwnd || !window || !target)
        return;
    std::wstring copy = tipText;
    TOOLINFOW ti{sizeof ti};
    ti.hwnd = window;
    ti.uId = (UINT_PTR)target;
    ti.lpszText = copy.data();
    SendMessageW(tooltipHwnd, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);
}

// Returns true when text or buttons changed, since the card is laid out around them.
static bool renderAssist() {
    using enum tv::assist::Text;
    const auto &s = model.assistState;
    std::wstring title, primary, secondary;
    if (s == "connecting") {
        title = assistText(Connecting);
        secondary = T(tv::i18n::Key::VddCancelBtn);
    } else if (s == "code") {
        title = model.assistCode;
        if (title.size() == 6)
            title.insert(3, L" ");
        primary = assistCopied ? T(tv::i18n::Key::BtnCopied) : assistText(tv::assist::Text::Copy);
        secondary = T(tv::i18n::Key::VddCancelBtn);
    } else if (s == "starting") {
        title = T(tv::i18n::Key::StatusStarting);
        secondary = T(tv::i18n::Key::VddCancelBtn);
    } else if (s == "active") {
        title = assistText(Active);
        secondary = assistText(End);
    } else {
        title = assistText(s == "offline" ? Offline : s == "failed" ? Failed : Title);
        primary = assistText(GetCode);
    }
    const bool show = shareTab == ShareTab::Assist;
    bool changed = false;
    const auto update = [&](int id, const std::wstring &label) {
        const bool visible = show && !label.empty();
        changed |= controls[id].text != label || controls[id].visible != visible;
        set(id, label);
        showIfChanged(id, visible);
        enableIfChanged(id, model.reachable);
    };
    update(AssistTitle, title);
    update(AssistPrimary, primary);
    update(AssistSecondary, secondary);
    showIfChanged(TabAssist, tv::assist::configured());
    return changed;
}

void render(bool forceLayout) {
    if (!window || !IsWindow(window))
        return;

    auto &c = renderCache;
    bool needLayout = forceLayout || !c.initialized;
    bool needHeaderRedraw = false;

    if (!c.initialized || c.language != model.language) {
        c.language = model.language;
        appliedLanguage = model.language;
        fonts();
        set(SectionLabel, T(tv::i18n::Key::SectionShareThisPc));
        set(TsOpenConsole, T(tv::i18n::Key::TailscaleOpenConsole));
        set(TsGetTailscale, T(tv::i18n::Key::TailscaleGetTailscale));
        set(PeersTitle, T(tv::i18n::Key::SectionMyDevices));
        set(TabAssist, assistText(tv::assist::Text::Tab));
        set(RemoteUnlock, T(tv::i18n::Key::RemoteUnlockLabel));
        set(Login, T(tv::i18n::Key::LaunchAtLoginLabel));
        set(NoInterface, T(tv::i18n::Key::DirectStatusNoInterface));
        updateTooltipText(RemoteUnlock, T(tv::i18n::Key::RemoteUnlockTooltip));
        updateTooltipText(DirPortPill, T(tv::i18n::Key::DirectPortTooltip));
        updateTooltipText(DirResetBtn, T(tv::i18n::Key::DirectRotateTooltip));
        needLayout = true;
    }

    const bool urlChanged = !c.initialized || c.tailscaleQrUrl != model.url;
    if (urlChanged) {
        if (c.initialized && tsCopied) {
            tsCopied = false;
            KillTimer(window, 2);
        }
        c.tailscaleQrUrl = model.url;
        qr.reset();
        if (!model.url.empty())
            qr = QrCode::encodeText(utf8(model.url).c_str());
        invalidateControl(QR);
        needLayout = true;
    }

    set(HostLabel, model.name.empty() ? T(tv::i18n::Key::ThisPc) : model.name);
    std::wstring hintText;
    if (!hasFetched)
        hintText = T(tv::i18n::Key::HintStartingHost);
    else if (!model.reachable)
        hintText = T(tv::i18n::Key::HintWaitingHost);
    else if (!model.url.empty() && !model.displays)
        hintText = T(tv::i18n::Key::HintConnectDisplay);
    else if (!model.url.empty())
        hintText = T(tv::i18n::Key::HintScanOrCopy);
    else if (isTailscaleNotInstalled())
        hintText = T(tv::i18n::Key::TailscaleNotInstalled);
    else if (isTailscaleHttpsRequired())
        hintText = T(tv::i18n::Key::TailscaleHttpsRequired);
    else if (isTailscaleUnexpectedError())
        hintText = T(tv::i18n::Key::AiTailscaleFailed);
    else if (!model.networkError.empty())
        hintText = model.networkError;
    else
        hintText = T(tv::i18n::Key::HintConnectingTailscale);
    set(HintLabel, hintText);

    const bool nextErrHint = model.url.empty() && !model.networkError.empty();
    if (nextErrHint != c.errHint) {
        c.errHint = nextErrHint;
        invalidateControl(HintLabel);
    }

    set(Copy, T(tsCopied ? tv::i18n::Key::BtnCopied : tv::i18n::Key::BtnCopyLink));
    set(TsCopyAiBtn, T(tsAiCopied ? tv::i18n::Key::AiCopiedBtn : tv::i18n::Key::AiCopyBtn));
    if (tsAiCopied != c.tsAiCopied) {
        c.tsAiCopied = tsAiCopied;
        needLayout = true;
    }

    const bool showTs = (shareTab == ShareTab::Tailscale);
    const bool httpsReq = isTailscaleHttpsRequired();
    const bool tsUnexpected = isTailscaleUnexpectedError();
    const bool tsNotInstalled = isTailscaleNotInstalled();
    if (httpsReq != c.httpsReq || tsUnexpected != c.tsUnexpected || tsNotInstalled != c.tsNotInstalled) {
        c.httpsReq = httpsReq;
        c.tsNotInstalled = tsNotInstalled;
        c.tsUnexpected = tsUnexpected;
        needLayout = true;
    }
    showIfChanged(HostLabel, showTs);
    showIfChanged(HintLabel, showTs);
    showIfChanged(Copy, showTs && !model.url.empty());
    showIfChanged(QR, showTs && !model.url.empty() && !compact() && qr.has_value());
    enableIfChanged(Copy, !model.url.empty());
    enableIfChanged(QR, !model.url.empty());
    showIfChanged(TsOpenConsole, showTs && httpsReq);
    enableIfChanged(TsOpenConsole, showTs && httpsReq);
    showIfChanged(TsGetTailscale, showTs && tsNotInstalled);
    enableIfChanged(TsGetTailscale, showTs && tsNotInstalled);
    showIfChanged(TsCopyAiBtn, showTs && tsUnexpected);
    enableIfChanged(TsCopyAiBtn, showTs && tsUnexpected);

    const bool showDirect = (shareTab == ShareTab::Direct);
    const bool showExpanded = showDirect && model.directEnabled;
    const bool hasDirectErr = !model.directError.empty();
    set(DirectTitle, T(tv::i18n::Key::DirectCardTitle));
    set(DirPortPill, L":" + std::to_wstring(model.directPort));
    std::wstring sub = hasDirectErr        ? T(tv::i18n::Key::AiDirectFailed)
                     : model.directEnabled ? T(tv::i18n::Key::DirectSubtitleActive)
                                           : T(tv::i18n::Key::DirectSubtitleInactive);
    set(DirectSubtitle, sub);
    set(DirCopyAiBtn, T(dirAiCopied ? tv::i18n::Key::AiCopiedBtn : tv::i18n::Key::AiCopyBtn));
    set(DirCopyBtn, T(directCopied ? tv::i18n::Key::BtnCopied : tv::i18n::Key::BtnCopyLink));
    if (dirAiCopied != c.dirAiCopied) {
        c.dirAiCopied = dirAiCopied;
        needLayout = true;
    }
    if (hasDirectErr != c.directError) {
        c.directError = hasDirectErr;
        invalidateControl(DirectSubtitle);
        needLayout = true;
    }

    if (!model.directAddresses.empty()) {
        directAddrIndex = std::clamp(directAddrIndex, 0, int(model.directAddresses.size()) - 1);
        set(DirAddrCombo, model.directAddresses[directAddrIndex].label);
    } else {
        set(DirAddrCombo, L"");
    }

    auto share = model.directEnabled ? currentDirectShareUrl() : L"";
    auto qrUrl = model.directEnabled ? currentDirectQrUrl() : L"";
    if (directQrText != qrUrl) {
        directQrText = qrUrl;
        directQr.reset();
        if (!qrUrl.empty())
            directQr = QrCode::encodeText(utf8(qrUrl).c_str());
        invalidateControl(DirQrBtn);
    }

    showIfChanged(DirectTitle, showDirect);
    showIfChanged(DirectSubtitle, showDirect);
    showIfChanged(DirToggle, showDirect);
    showIfChanged(DirCopyAiBtn, showDirect && hasDirectErr);
    showIfChanged(DirPortPill, showDirect);
    showIfChanged(DirAddrCombo, showExpanded && !model.directAddresses.empty());
    showIfChanged(NoInterface, showExpanded && model.directAddresses.empty());
    showIfChanged(DirCopyBtn, showExpanded);
    showIfChanged(DirResetBtn, showExpanded);
    showIfChanged(DirQrBtn, showExpanded && directQr.has_value());

    enableIfChanged(DirToggle, model.reachable);
    enableIfChanged(DirCopyAiBtn, showDirect && hasDirectErr);
    enableIfChanged(DirPortPill, model.reachable);
    enableIfChanged(DirCopyBtn, showExpanded && !share.empty());
    enableIfChanged(DirResetBtn, showExpanded && model.reachable);
    enableIfChanged(DirQrBtn, showExpanded && directQr.has_value());

    needLayout |= renderAssist();
    if (model.assistState != c.assistState || assistCopied != c.assistCopied) {
        c.assistState = model.assistState;
        c.assistCopied = assistCopied;
        invalidateControl(TabAssist);
        needLayout = true;
    }

    if (model.directEnabled != c.directEnabled) {
        c.directEnabled = model.directEnabled;
        invalidateControl(DirToggle);
    }

    const bool tsActive = !model.url.empty() && model.networkError.empty();
    const bool dirActive = model.directEnabled && model.directError.empty();
    if (!c.initialized || shareTab != c.shareTab || tsActive != c.tsActive)
        invalidateControl(TabTailscale);
    if (!c.initialized || shareTab != c.shareTab || dirActive != c.dirActive)
        invalidateControl(TabDirect);
    if (shareTab != c.shareTab)
        needLayout = true;
    c.shareTab = shareTab;
    c.tsActive = tsActive;
    c.dirActive = dirActive;

    const bool online = tsActive || dirActive;
    const std::wstring nextState = !hasFetched         ? T(tv::i18n::Key::StatusStarting)
                                   : !online           ? T(tv::i18n::Key::StatusOffline)
                                   : !model.displays   ? T(tv::i18n::Key::StatusNoDisplay)
                                   : model.connections ? tv::i18n::format(T(tv::i18n::Key::StatusConnectedFmt), L"{n}",
                                                                          std::to_wstring(model.connections))
                                                       : T(tv::i18n::Key::StatusReady);
    if (controls[StatusLabel].text != nextState) {
        set(StatusLabel, nextState);
        needLayout = true;
        needHeaderRedraw = true;
    }

    if (controls.size() != FirstPeer + peers.size())
        controls.resize(FirstPeer + peers.size());
    const bool emptyVisible = peers.empty();
    const std::wstring emptyText = (!hasFetched && discovering)
        ? T(tv::i18n::Key::DevicesLooking)
        : T(stalePeers ? tv::i18n::Key::DevicesLoadFailed : tv::i18n::Key::DevicesEmpty);
    if (controls[EmptyLabel].visible != emptyVisible) {
        controls[EmptyLabel].visible = emptyVisible;
        needLayout = true;
    }
    set(EmptyLabel, emptyText);
    if (c.peerCount != peers.size()) {
        c.peerCount = peers.size();
        fitWindowHeight();
        needLayout = true;
    }

    set(FooterVersion, L"v" + tv::i18n::toWide(tv::updater::displayVersion()));
    const bool nextFooterIcon = dialogs.updateApplyBusy || model.updateState != "idle";
    if (!c.initialized || nextFooterIcon != c.footerIcon) {
        c.footerIcon = nextFooterIcon;
        c.updateState = model.updateState;
        c.updateProgress = model.updateProgress;
        needLayout = true;
    } else if (model.updateState != c.updateState || std::fabs(model.updateProgress - c.updateProgress) >= 0.005) {
        c.updateState = model.updateState;
        c.updateProgress = model.updateProgress;
        invalidateControl(FooterVersion);
    }

    if (model.updateState == "verifying" || model.updateState == "installing") {
        SetTimer(window, 8, 30, nullptr);
    } else {
        KillTimer(window, 8);
    }

    std::wstring footerTip;
    if (model.updateState == "available" || model.updateState == "error") {
        std::wstring ver = tv::i18n::toWide(model.updateAvailable.empty() && dialogs.activeUpdateInfo
                                                ? dialogs.activeUpdateInfo->version
                                                : model.updateAvailable);
        footerTip = T(tv::i18n::Key::UpdateAvailableTitle);
        if (!ver.empty()) footerTip += L" (v" + ver + L")";
    } else if (model.updateState == "downloading") {
        footerTip = T(tv::i18n::Key::UpdateDownloading);
    } else if (model.updateState == "verifying") {
        footerTip = T(tv::i18n::Key::UpdateVerifying);
    } else if (model.updateState == "installing") {
        footerTip = T(tv::i18n::Key::UpdateInstalling);
    } else {
        footerTip = T(tv::i18n::Key::UpdateCheckMenu);
    }
    if (!c.initialized || footerTip != c.footerTooltip) {
        c.footerTooltip = footerTip;
        updateTooltipText(FooterVersion, footerTip);
    }

    // Fork: next to an installed TailRemote, which starts by itself, the single exe can only turn that off.
    static const bool besides = tv::isSingleExe() && tv::installedBesides();
    if (besides) {
        showIfChanged(Login, false);
        showIfChanged(RemoteUnlock, model.remoteUnlock || serviceBusy);
    }
    enableIfChanged(Login, model.reachable && !settingsBusy);
    enableIfChanged(RemoteUnlock, !serviceBusy);
    if (!c.initialized || model.login != c.login) {
        c.login = model.login;
        invalidateControl(Login);
    }
    if (!c.initialized || model.remoteUnlock != c.remoteUnlock) {
        c.remoteUnlock = model.remoteUnlock;
        invalidateControl(RemoteUnlock);
    }

    const bool wantFastPoll = (model.reachable && model.url.empty() && model.networkError.empty()) || assistWaiting();
    if (wantFastPoll != c.fastPoll) {
        c.fastPoll = wantFastPoll;
        SetTimer(window, 1, c.fastPoll ? 300 : 2000, nullptr);
    }

    c.initialized = true;
    startCardAnimation();
    if (needLayout)
        layout();
    if (needHeaderRedraw) {
        RECT hdr{0, 0, px(width), px(kHeaderH)};
        RedrawWindow(window, &hdr, nullptr, RDW_INVALIDATE);
    }
}

void applyAssist(std::string state, std::wstring code) {
    const bool changed = state != model.assistState;
    const auto connected = [](const std::string &s) { return s == "starting" || s == "active"; };
    const bool joined = connected(state) && !connected(model.assistState);
    const bool first = !hasFetched;
    model.assistState = std::move(state);
    model.assistCode = std::move(code);
    if (!changed)
        return;
    assistCopied = false;
    KillTimer(window, 15);
    // Whatever was pressed or focused belongs to the previous buttons.
    if (pressedControl == AssistPrimary || pressedControl == AssistSecondary)
        pressedControl = 0;
    if (first || joined)
        shareTab = ShareTab::Assist;
    if (!joined)
        return;
    // Show who is in control and how to end it, without taking the focus from either person.
    if (portWindow)
        DestroyWindow(portWindow);
    scrollY = 0;
    if (IsIconic(window))
        ShowWindow(window, SW_SHOWNOACTIVATE);
    SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(window, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

void apply(Snapshot next) {
    applyAssist(next.assistState, next.assistCode);
    if (directToggleInFlight || desiredDirectEnabled.has_value()) {
        next.directEnabled = desiredDirectEnabled.value_or(model.directEnabled);
    }
    const bool tsWentOffline = !model.url.empty() && next.url.empty();
    const bool tsCameOnline = model.url.empty() && !next.url.empty();
    if (next.reachable) {
        if (next.updateState == "idle" && !dialogs.updateApplyBusy) {
            dialogs.activeUpdateInfo.reset();
        }
        if (dialogs.updateApplyBusy && next.updateState == "idle") {
            next.updateState = model.updateState;
            next.updateProgress = model.updateProgress;
            next.updateAvailable = model.updateAvailable;
            next.updateNotes = model.updateNotes;
            next.updateCurrent = model.updateCurrent;
        }
        if (!next.updateAvailable.empty()) {
            dialogs.activeUpdateCurrentVer = next.updateCurrent.empty() ? tv::updater::currentVersion() : next.updateCurrent;
        }
    } else if (dialogs.activeUpdateInfo && next.updateState == "idle" && !dialogs.updateApplyBusy) {
        next.updateState = "available";
        next.updateAvailable = dialogs.activeUpdateInfo->version;
        next.updateNotes = dialogs.activeUpdateInfo->notes;
        next.updateCurrent = dialogs.activeUpdateCurrentVer;
    }
    hasFetched = true;
    model = std::move(next);
    render();
    if (tsWentOffline || tsCameOnline)
        beginDiscovery();
    if (model.writeFailed)
        MessageBoxW(window, T(tv::i18n::Key::ErrUpdateLogin).c_str(), T(tv::i18n::Key::AppTitle).c_str(),
                    MB_ICONWARNING);
}

} // namespace panel_ui
