// Tray hover preview. Shell_NotifyIcon supplies the anchor and popup lifetime.
namespace trayTip {
static HWND window;
static int shortcutAction = -1;
static constexpr UINT_PTR dismissTimer = 2;
static bool opening;
static float progress;
static double previousFrame;
static constexpr UINT_PTR fadeTimer = 1;

static void AdvanceFade(HWND h)
{
    double now = FlyNow();
    float elapsed = (float)(now - previousFrame);
    previousFrame = now;
    progress = std::clamp(progress + (opening ? elapsed / 250.f : -elapsed / 180.f), 0.f, 1.f);
    float opacity = progress * progress * (3.f - 2.f * progress);
    SetLayeredWindowAttributes(h, 0, (BYTE)(opacity * 255.f + 0.5f), LWA_ALPHA);
    if ((opening && progress == 1.f) || (!opening && progress == 0.f)) {
        KillTimer(h, fadeTimer);
        if (!opening) DestroyWindow(h);
    }
}
static void Fade(bool show)
{
    if (!window || opening == show) return;
    opening = show;
    previousFrame = FlyNow();
    BOOL animate = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0);
    if (!animate || !SetTimer(window, fadeTimer, 15, nullptr)) {
        progress = show ? 1.f : 0.f;
        AdvanceFade(window);
    }
}
static void Paint(HWND h)
{
    using namespace panel;
    RECT client{};
    GetClientRect(h, &client);
    float dpi = (float)GetDpiForWindow(h);
    ID2D1HwndRenderTarget *target = nullptr;
    if (!f2d || FAILED(f2d->CreateHwndRenderTarget(
        D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi),
        D2D1::HwndRenderTargetProperties(h, D2D1::SizeU(client.right, client.bottom)), &target))) return;
    auto saved = rt;
    rt = target;
    rt->BeginDraw();
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    if (usingBaseus) {
        BaseusLogo(10, 12, 52);
        Text(L"Bass EP10 Pro", fSection, D2D1::RectF(70, 4, 230, 36), th.text);
    } else {
    rt->SetTransform(D2D1::Matrix3x2F::Scale(0.55f, 0.55f));
    Logo(20, 16);
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    Text(L"MeloBuds Pro", fSection, D2D1::RectF(59, 4, 174, 36), th.text);
    }
    if (shortcutAction >= 0) {
        const char *icons[] = {ico::Shield, ico::Ear, ico::Headphone};
        Round(D2D1::RectF(12, 40, 272, 84), 8, th.accent);
        if (shortcutAction < 3)
            Icon(icons[shortcutAction], D2D1::RectF(22, 40, 56, 84), th.onAccent, true);
        else
            CodecBadge(shortcutAction - 3, 42, 62, th.onAccent);
        Text(shortcuts::bindings[shortcutAction].label, fTitle,
             D2D1::RectF(shortcutAction < 3 ? 66.f : 84.f, 40, 260, 84), th.onAccent);
    } else if (usingBaseus) {
        auto s = baseus::Snapshot();
        Round(D2D1::RectF(8,36,236,88), 8, th.card, &th.border);
        Text(L"Controle de ruído", fSmall, D2D1::RectF(18,38,226,60), th.sub);
        const wchar_t *modes[] = {L"Normal", L"Cancelamento", L"Transparência"};
        Text(s.mode < 0 ? L"Sem leitura" : modes[s.mode], fTitle, D2D1::RectF(18,58,226,83), th.text);
    } else {
        Codec c = CurrentCodec();
        Text(c == Codec::Aac ? L"AAC" : c == Codec::Sbc ? L"SBC" : L"LDAC", fSection,
             D2D1::RectF(177, 6, 232, 32), th.sub, DWRITE_TEXT_ALIGNMENT_TRAILING);
        int level[2];
        bool charging[2];
        {
            std::lock_guard<std::mutex> lock(g.m);
            level[0] = g.left; level[1] = g.right;
            charging[0] = g.leftChg; charging[1] = g.rightChg;
        }
        for (int i = 0; i < 2; ++i) {
            float x = 8.f + 116.f * i;
            bool known = level[i] > 0 && level[i] <= 100;
            Round(D2D1::RectF(x, 36, x + 112, 88), 8, th.card, &th.border);
            BudIcon(x + 9, 51, i == 1, known ? th.text : th.sub);
            Text(i ? L"Direito" : L"Esquerdo", fSmall, D2D1::RectF(x + 33, 39, x + 108, 59), th.sub);
            auto value = known ? std::to_wstring(level[i]) + L"%" : std::wstring(L"—");
            auto color = !known ? th.sub : charging[i] ? Rgb(0x34C759) : level[i] <= 20 ? Rgb(0xFF5F5F) : th.text;
            Text(value, fTitle, D2D1::RectF(x + 33, 58, x + 88, 82), color);
            if (known && charging[i])
                Icon(ico::Bolt, D2D1::RectF(x + 85, 58, x + 104, 82), color);
        }
        auto link = LinkStatus();
        if (!link.empty())
            Text(link, fSmall, D2D1::RectF(12, 92, 232, 113), th.sub);
    }
    rt->EndDraw();
    rt = saved;
    target->Release();
}
static LRESULT CALLBACK Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps); Paint(h); EndPaint(h, &ps);
        return 0;
    }
    if (msg == WM_TIMER && wp == fadeTimer) { AdvanceFade(h); return 0; }
    if (msg == WM_TIMER && wp == dismissTimer) {
        KillTimer(h, dismissTimer);
        Fade(false);
        return 0;
    }
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_DESTROY) { window = nullptr; shortcutAction = -1; }
    return DefWindowProcW(h, msg, wp, lp);
}
static constexpr UINT_PTR hoverTimer = 42; // on the tray message window
static ULONGLONG hoverStarted;
static bool shellOpened;
static POINT hoverAnchor;
static RECT hoverRect;

static void CancelHover()
{
    KillTimer(g_hwnd, hoverTimer);
    hoverStarted = 0;
    shellOpened = false;
}
static void Close()
{
    CancelHover();
    if (window) DestroyWindow(window);
}
static HWND Create(POINT anchor, const wchar_t *title)
{
    HWND h = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
        L"QcyTrayTip", title, WS_POPUP, anchor.x, anchor.y, 1, 1, nullptr, nullptr, g_inst, nullptr);
    if (!h) return nullptr;
    window = h;
    return h;
}

static void Present(HWND h, int x, int y, SIZE size)
{
    StyleFlyout(h);
    progress = 0.f;
    opening = false;
    SetLayeredWindowAttributes(h, 0, 0, LWA_ALPHA);
    SetWindowPos(h, HWND_TOPMOST, x, y, size.cx, size.cy, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    UpdateWindow(h);
    Fade(true);
}

static void ShowShortcut(int action)
{
    CancelHover();
    if (window && shortcutAction < 0) Close();
    POINT anchor;
    GetCursorPos(&anchor);
    if (g_panel) {
        RECT panelRect;
        if (GetWindowRect(g_panel, &panelRect)) anchor = {panelRect.left, panelRect.top};
    }
    MONITORINFO monitor{sizeof(monitor)};
    if (!GetMonitorInfoW(MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST), &monitor)) return;
    panel::Init();
    panel::LoadTheme();
    bool fresh = !window;
    const wchar_t *title = shortcuts::bindings[action].label;
    HWND h = fresh ? Create(anchor, title) : window;
    if (!h) return;
    shortcutAction = action;
    UINT dpi = GetDpiForWindow(h);
    SIZE size{MulDiv(284, dpi, 96), MulDiv(96, dpi, 96)};
    int margin = MulDiv(12, dpi, 96);
    int x = monitor.rcWork.right - margin - size.cx, y = monitor.rcWork.bottom - margin - size.cy;
    if (fresh) Present(h, x, y, size);
    else {
        SetWindowTextW(h, title);
        SetWindowPos(h, HWND_TOPMOST, x, y, size.cx, size.cy, SWP_NOACTIVATE);
        InvalidateRect(h, nullptr, FALSE);
        Fade(true);
    }
    SetTimer(h, dismissTimer, 2200, nullptr);
}

static void Show(POINT anchor)
{
    if (shortcutAction >= 0 || g_menu || g_panel) return;
    if (window) { Fade(true); return; }
    panel::Init();
    panel::LoadTheme();
    NOTIFYICONIDENTIFIER item{sizeof(item)};
    item.hWnd = g_hwnd; item.uID = g_nid.uID;
    RECT icon{};
    bool haveIcon = SUCCEEDED(Shell_NotifyIconGetRect(&item, &icon));
    if (haveIcon) anchor = {(icon.left + icon.right) / 2, icon.top - 5};
    HWND h = Create(anchor, g_nid.szTip);
    if (!h) return;
    int dpi = GetDpiForWindow(h);
    SIZE size{MulDiv(244, dpi, 96), MulDiv(usingBaseus || LinkStatus().empty() ? 96 : 118, dpi, 96)};
    RECT pos{anchor.x - size.cx / 2, anchor.y - size.cy};
    CalculatePopupWindowPosition(&anchor, &size, TPM_CENTERALIGN | TPM_BOTTOMALIGN | TPM_WORKAREA,
                                 haveIcon ? &icon : nullptr, &pos);
    Present(h, pos.left, pos.top, size);

}

static void HoverTick()
{
    if (!hoverStarted) return;
    POINT cursor;
    if (!shellOpened && (!GetCursorPos(&cursor) || !PtInRect(&hoverRect, cursor))) {
        CancelHover();
        return;
    }
    if (shellOpened && GetTickCount64() - hoverStarted >= 1000) {
        CancelHover();
        Show(hoverAnchor);
    }
}

static void Hover(POINT anchor, bool fromShell)
{
    if (shortcutAction >= 0 || g_menu || g_panel) return;
    if (window) {
        if (fromShell) Fade(true);
        return;
    }
    if (fromShell) {
        hoverAnchor = anchor;
        shellOpened = true;
    }
    if (!hoverStarted) {
        NOTIFYICONIDENTIFIER item{sizeof(item)};
        item.hWnd = g_hwnd;
        item.uID = g_nid.uID;
        if (!fromShell && FAILED(Shell_NotifyIconGetRect(&item, &hoverRect))) return;
        hoverStarted = GetTickCount64();
        SetTimer(g_hwnd, hoverTimer, 20, nullptr);
    }
    HoverTick();
}
}
