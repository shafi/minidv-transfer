#include "main_window.h"
#include "core/avi_reader.h"
#include "core/google_photos.h"
#include <dwmapi.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <commdlg.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace dv::ui {

namespace {

constexpr UINT_PTR kUiTimerId = 101;
constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;

std::wstring Utf8ToW(const std::string& s) {
    if (s.empty()) return {};
    int sz = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(sz, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &out[0], sz);
    return out;
}

bool PointInRect(float x, float y, const D2D1_RECT_F& r) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

std::wstring FormatBytesHuman(uint64_t bytes) {
    wchar_t buf[64];
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        swprintf_s(buf, L"%.2f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024ULL * 1024ULL) {
        swprintf_s(buf, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else {
        swprintf_s(buf, L"%.0f KB", static_cast<double>(bytes) / 1024.0);
    }
    return buf;
}

std::wstring FormatDuration(double sec) {
    int s = std::max(0, static_cast<int>(sec));
    int h = s / 3600;
    int m = (s % 3600) / 60;
    int r = s % 60;
    wchar_t buf[32];
    swprintf_s(buf, L"%02d:%02d:%02d", h, m, r);
    return buf;
}

std::wstring ShortenPath(const std::wstring& path, size_t maxChars = 42) {
    if (path.size() <= maxChars) return path;
    return L"..." + path.substr(path.size() - (maxChars - 3));
}

// Lightweight native modal text input dialog (for renaming tape name / template)
struct TextPromptCtx {
    std::wstring title;
    std::wstring label;
    std::wstring value;
    bool accepted = false;
    HWND editHwnd = nullptr;
};

LRESULT CALLBACK TextPromptWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* ctx = reinterpret_cast<TextPromptCtx*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        ctx = reinterpret_cast<TextPromptCtx*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(ctx));

        BOOL dark = TRUE;
        DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &dark, sizeof(dark));

        HFONT hFont = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
            DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

        HWND lbl = CreateWindowW(L"STATIC", ctx->label.c_str(), WS_CHILD | WS_VISIBLE,
            16, 14, 380, 22, hwnd, nullptr, nullptr, nullptr);
        SendMessageW(lbl, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);

        ctx->editHwnd = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", ctx->value.c_str(),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
            16, 42, 380, 28, hwnd, reinterpret_cast<HMENU>(101), nullptr, nullptr);
        SendMessageW(ctx->editHwnd, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);

        HWND btnOk = CreateWindowW(L"BUTTON", L"Save", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
            224, 84, 82, 30, hwnd, reinterpret_cast<HMENU>(IDOK), nullptr, nullptr);
        HWND btnCancel = CreateWindowW(L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
            314, 84, 82, 30, hwnd, reinterpret_cast<HMENU>(IDCANCEL), nullptr, nullptr);
        SendMessageW(btnOk, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
        SendMessageW(btnCancel, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);

        SetFocus(ctx->editHwnd);
        SendMessageW(ctx->editHwnd, EM_SETSEL, 0, -1);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wParam) == IDOK && ctx) {
            wchar_t buf[512]{};
            GetWindowTextW(ctx->editHwnd, buf, 512);
            ctx->value = buf;
            ctx->accepted = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (LOWORD(wParam) == IDCANCEL) {
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

MainWindow::MainWindow()
    : vhsController_(controller_.Config()) {}

MainWindow::~MainWindow() {
    if (mcpServer_) mcpServer_->Stop();
    if (previewBitmap_) { previewBitmap_->Release(); previewBitmap_ = nullptr; }
    vhsController_.StopRecording();
    vhsController_.StopMonitor();
    controller_.StopActiveWorkflow();
    controller_.StopMonitor();
}

bool MainWindow::Create(HINSTANCE hInst, int nCmdShow) {
    hInst_ = hInst;
    if (!d2d_.InitFactories()) return false;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = MainWindow::WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(15, 17, 23));
    wc.lpszClassName = L"MiniDvTransferMainWindow";
    RegisterClassExW(&wc);

    // Also register helper text-prompt window class
    WNDCLASSEXW pwc{};
    pwc.cbSize = sizeof(pwc);
    pwc.lpfnWndProc = TextPromptWndProc;
    pwc.hInstance = hInst;
    pwc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    pwc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    pwc.lpszClassName = L"MiniDvTextPrompt";
    RegisterClassExW(&pwc);

    RECT rc{ 0, 0, 1340, 840 };
    AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0);

    hwnd_ = CreateWindowExW(
        0,
        wc.lpszClassName,
        L"MiniDV Transfer — Modern Re-imagined WinDV (IEEE 1394)",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, hInst, this);

    if (!hwnd_) return false;

    // Enable Windows 10/11 Immersive Dark Title Bar
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd_, kDwmwaUseImmersiveDarkMode, &dark, sizeof(dark));

    RefreshDeviceList(true);

    mcpServer_ = std::make_unique<McpServer>(
        controller_,
        vhsController_,
        [this]() { return activeTab_; },
        [this]() { if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE); });
    if (controller_.Config().enableMcpServer) {
        mcpServer_->Start(controller_.Config().mcpServerPort);
    }

    ShowWindow(hwnd_, nCmdShow);
    UpdateWindow(hwnd_);
    SetTimer(hwnd_, kUiTimerId, 33, nullptr); // ~30 Hz smooth UI refresh
    return true;
}

int MainWindow::RunMessageLoop() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK MainWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    MainWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<MainWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->HandleMessage(msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT MainWindow::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMinTrackSize.x = 1100;
        mmi->ptMinTrackSize.y = 700;
        return 0;
    }
    case WM_SIZE:
        OnResize(LOWORD(lParam), HIWORD(lParam));
        return 0;

    case WM_PAINT:
        OnPaint();
        ValidateRect(hwnd_, nullptr);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_MOUSEMOVE:
        OnMouseMove(static_cast<float>(LOWORD(lParam)), static_cast<float>(HIWORD(lParam)));
        return 0;

    case WM_LBUTTONDOWN:
        SetCapture(hwnd_);
        OnLButtonDown(static_cast<float>(LOWORD(lParam)), static_cast<float>(HIWORD(lParam)));
        return 0;

    case WM_LBUTTONUP:
        ReleaseCapture();
        OnLButtonUp(static_cast<float>(LOWORD(lParam)), static_cast<float>(HIWORD(lParam)));
        return 0;

    case WM_TIMER:
        if (wParam == kUiTimerId) OnTimer();
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd_, kUiTimerId);
        if (mcpServer_) mcpServer_->Stop();
        vhsController_.StopRecording();
        vhsController_.StopMonitor();
        controller_.StopActiveWorkflow();
        controller_.StopMonitor();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

void MainWindow::OnResize(UINT w, UINT h) {
    if (w == 0 || h == 0) return;
    clientW_ = static_cast<float>(w);
    clientH_ = static_cast<float>(h);
    d2d_.Resize(w, h);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::OnTimer() {
    animTick_++;
    if (animTick_ % 8 == 0) {
        lastDeckStatus_ = controller_.PollDeckStatus();
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::OnMouseMove(float x, float y) {
    mouseX_ = x;
    mouseY_ = y;
    std::string newHover;
    for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
        if (it->enabled && PointInRect(x, y, it->rect)) {
            newHover = it->id;
            break;
        }
    }
    if (newHover != hoveredId_) {
        hoveredId_ = newHover;
        SetCursor(LoadCursorW(nullptr, hoveredId_.empty() ? IDC_ARROW : IDC_HAND));
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void MainWindow::OnLButtonDown(float x, float y) {
    mouseX_ = x;
    mouseY_ = y;
    mouseDown_ = true;
    pressedId_.clear();
    for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
        if (it->enabled && PointInRect(x, y, it->rect)) {
            pressedId_ = it->id;
            break;
        }
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::OnLButtonUp(float x, float y) {
    mouseDown_ = false;
    std::string clickedId;
    std::function<void()> action;

    for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
        if (it->enabled && PointInRect(x, y, it->rect)) {
            clickedId = it->id;
            if (clickedId == pressedId_) action = it->onClick;
            break;
        }
    }
    pressedId_.clear();

    if (showDeviceMenu_ && clickedId.rfind("devitem_", 0) != 0 && clickedId != "btn_device_menu") {
        showDeviceMenu_ = false;
    }
    if (showVhsVideoMenu_ && clickedId.rfind("vhsvid_", 0) != 0 && clickedId != "vhs_vid_sel") {
        showVhsVideoMenu_ = false;
    }
    if (showVhsAudioMenu_ && clickedId.rfind("vhsaud_", 0) != 0 && clickedId != "vhs_aud_sel") {
        showVhsAudioMenu_ = false;
    }

    if (action) action();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::RefreshDeviceList(bool autoConnectIfEmpty) {
    devices_ = controller_.RefreshDevices();
    if (autoConnectIfEmpty && !controller_.IsDeviceConnected() && !devices_.empty()) {
        controller_.SelectDevice(devices_[0].id);
    }
}

void MainWindow::OpenFolderInExplorer(const std::wstring& folder) {
    EnsureDirectoryExists(folder);
    ShellExecuteW(hwnd_, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

bool MainWindow::BrowseForFolder(std::wstring& inOutFolder) {
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IFileOpenDialog, reinterpret_cast<void**>(&dlg))) || !dlg) {
        return false;
    }
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dlg->SetTitle(L"Select Capture Destination Folder");

    bool ok = false;
    if (SUCCEEDED(dlg->Show(hwnd_))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && item) {
            PWSTR pszPath = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath) {
                inOutFolder = pszPath;
                CoTaskMemFree(pszPath);
                ok = true;
            }
            item->Release();
        }
    }
    dlg->Release();
    return ok;
}

bool MainWindow::BrowseForDvFile(std::wstring& inOutFile, const wchar_t* title) {
    wchar_t buf[MAX_PATH]{};
    if (!inOutFile.empty() && inOutFile.size() < MAX_PATH) {
        wcscpy_s(buf, inOutFile.c_str());
    }
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = L"DV Video Files (*.avi;*.dv)\0*.avi;*.dv\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
        inOutFile = buf;
        return true;
    }
    return false;
}

bool MainWindow::BrowseForJsonFile(std::wstring& inOutFile, const wchar_t* title) {
    wchar_t buf[MAX_PATH]{};
    if (!inOutFile.empty() && inOutFile.size() < MAX_PATH) {
        wcscpy_s(buf, inOutFile.c_str());
    }
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = L"Google OAuth Client JSON (*.json)\0*.json\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
        inOutFile = buf;
        return true;
    }
    return false;
}

bool MainWindow::PromptTextInput(const std::wstring& title, const std::wstring& prompt, std::wstring& inOutValue, bool allowEmpty) {
    TextPromptCtx ctx{ title, prompt, inOutValue, false, nullptr };
    RECT pr{};
    GetWindowRect(hwnd_, &pr);
    int dlgW = 428, dlgH = 166;
    int px = pr.left + ((pr.right - pr.left) - dlgW) / 2;
    int py = pr.top + ((pr.bottom - pr.top) - dlgH) / 2;

    EnableWindow(hwnd_, FALSE);
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"MiniDvTextPrompt", title.c_str(),
        WS_POPUP | WS_CAPTION | WS_SYSMENU, px, py, dlgW, dlgH, hwnd_, nullptr, hInst_, &ctx);
    ShowWindow(dlg, SW_SHOW);

    MSG m{};
    while (IsWindow(dlg) && GetMessageW(&m, nullptr, 0, 0)) {
        if (!IsDialogMessageW(dlg, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    EnableWindow(hwnd_, TRUE);
    SetForegroundWindow(hwnd_);

    if (ctx.accepted && (allowEmpty || !ctx.value.empty())) {
        inOutValue = ctx.value;
        return true;
    }
    return false;
}

void MainWindow::ShowGooglePhotosSetupGuide() {
    const wchar_t* guide =
        L"Google Photos Upload Setup (OAuth Desktop App):\n\n"
        L"1. Open console.cloud.google.com and create/select a project.\n"
        L"2. Enable the \"Photos Library API\".\n"
        L"3. Under APIs & Services -> OAuth consent screen:\n"
        L"   - Add yourself as a Test User.\n"
        L"4. Under Credentials -> Create Credentials -> OAuth client ID:\n"
        L"   - Application type: Desktop app -> Download JSON.\n"
        L"5. Click \"Import client_secret.json\", then click \"Sign in with Google\".\n\n"
        L"Note: Per Google Photos Library API rules, \"Add to Album\" creates or reuses albums owned by MiniDV Transfer. "
        L"Leave Album Name set to Auto to create one album per tape, or enter a custom album name to group multiple tapes together.";
    MessageBoxW(hwnd_, guide, L"Google Photos Setup Guide", MB_OK | MB_ICONINFORMATION);
}

void MainWindow::RegisterHit(const std::string& id, const D2D1_RECT_F& r, std::function<void()> cb, bool enabled) {
    hits_.push_back({ id, r, std::move(cb), enabled });
}

void MainWindow::DrawButton(
    const std::string& id,
    const D2D1_RECT_F& r,
    const std::wstring& label,
    std::function<void()> onClick,
    bool primary,
    bool danger,
    bool active,
    bool enabled,
    float radius)
{
    RegisterHit(id, r, std::move(onClick), enabled);
    bool hover = enabled && (hoveredId_ == id);
    bool down = enabled && mouseDown_ && (pressedId_ == id);

    D2D1_COLOR_F bg = ThemeColors::BgControl;
    D2D1_COLOR_F border = ThemeColors::Border;
    D2D1_COLOR_F fg = enabled ? ThemeColors::TextPrimary : ThemeColors::TextMuted;

    if (danger) {
        bg = hover ? ThemeColors::CrimsonHover : ThemeColors::Crimson;
        border = ThemeColors::Crimson;
    } else if (primary) {
        bg = hover ? ThemeColors::AccentHover : ThemeColors::AccentStrong;
        border = ThemeColors::Accent;
    } else if (active) {
        bg = ThemeColors::AccentSoft;
        border = ThemeColors::Accent;
        fg = ThemeColors::Accent;
    } else if (down) {
        bg = ThemeColors::BgControlDown;
        border = ThemeColors::BorderLight;
    } else if (hover) {
        bg = ThemeColors::BgControlHover;
        border = ThemeColors::BorderLight;
    }

    if (!enabled) {
        bg.a *= 0.45f;
        border.a *= 0.45f;
    }

    d2d_.FillRounded(r, radius, bg);
    d2d_.StrokeRounded(r, radius, border, active ? 1.3f : 1.0f);
    d2d_.DrawTextStr(label, r, primary || danger ? d2d_.FontHeading() : d2d_.FontBody(),
        fg, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

void MainWindow::DrawToggleRow(
    const std::string& id,
    const D2D1_RECT_F& r,
    const std::wstring& label,
    bool value,
    std::function<void()> onToggle)
{
    RegisterHit(id, r, std::move(onToggle), true);
    bool hover = (hoveredId_ == id);
    if (hover) {
        d2d_.FillRounded(r, 6.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.04f));
    }

    D2D1_RECT_F lblRect = { r.left + 4, r.top, r.right - 46, r.bottom };
    d2d_.DrawTextStr(label, lblRect, d2d_.FontBody(), ThemeColors::TextPrimary,
        DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    // Pill switch on the right
    float swW = 36.0f, swH = 19.0f;
    float swX = r.right - swW - 4.0f;
    float swY = r.top + (r.bottom - r.top - swH) * 0.5f;
    D2D1_RECT_F track{ swX, swY, swX + swW, swY + swH };
    d2d_.FillRounded(track, swH * 0.5f, value ? ThemeColors::AccentStrong : ThemeColors::BgControl);
    d2d_.StrokeRounded(track, swH * 0.5f, value ? ThemeColors::Accent : ThemeColors::BorderLight, 1.0f);

    float knobR = 6.5f;
    float knobCx = value ? (track.right - 10.0f) : (track.left + 10.0f);
    float knobCy = swY + swH * 0.5f;
    d2d_.RT()->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobCx, knobCy), knobR, knobR),
        d2d_.Brush(ThemeColors::TextPrimary));
}

void MainWindow::DrawStepperRow(
    const std::string& idPrefix,
    const D2D1_RECT_F& r,
    const std::wstring& label,
    const std::wstring& valueText,
    std::function<void()> onDec,
    std::function<void()> onInc)
{
    D2D1_RECT_F lblRect{ r.left + 4, r.top, r.right - 150, r.bottom };
    d2d_.DrawTextStr(label, lblRect, d2d_.FontBody(), ThemeColors::TextSecondary,
        DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    float btnW = 26.0f, btnH = 24.0f;
    float y = r.top + (r.bottom - r.top - btnH) * 0.5f;
    D2D1_RECT_F rDec{ r.right - 144, y, r.right - 144 + btnW, y + btnH };
    D2D1_RECT_F rVal{ rDec.right + 4, y, r.right - btnW - 8, y + btnH };
    D2D1_RECT_F rInc{ r.right - btnW - 4, y, r.right - 4, y + btnH };

    DrawButton(idPrefix + "_dec", rDec, L"−", std::move(onDec), false, false, false, true, 5.0f);
    d2d_.FillRounded(rVal, 5.0f, ThemeColors::BgCanvas);
    d2d_.StrokeRounded(rVal, 5.0f, ThemeColors::Border, 1.0f);
    d2d_.DrawTextStr(valueText, rVal, d2d_.FontMono(), ThemeColors::TextPrimary,
        DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    DrawButton(idPrefix + "_inc", rInc, L"+", std::move(onInc), false, false, false, true, 5.0f);
}

void MainWindow::SyncPreviewBitmap() {
    PreviewImage img;
    bool got = (activeTab_ == CaptureMode::VhsCapture)
        ? vhsController_.CopyLatestPreview(img, vhsPreviewVersion_)
        : controller_.CopyLatestPreview(img, previewVersion_);
    if (!got) return;
    if (!d2d_.RT() || img.width <= 0 || img.height <= 0) return;

    if (!previewBitmap_ || previewBmpW_ != img.width || previewBmpH_ != img.height) {
        if (previewBitmap_) { previewBitmap_->Release(); previewBitmap_ = nullptr; }
        D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        d2d_.RT()->CreateBitmap(D2D1::SizeU(img.width, img.height), props, &previewBitmap_);
        previewBmpW_ = img.width;
        previewBmpH_ = img.height;
    }
    if (previewBitmap_) {
        D2D1_RECT_U dst{ 0, 0, static_cast<UINT32>(img.width), static_cast<UINT32>(img.height) };
        previewBitmap_->CopyFromMemory(&dst, img.bgra.data(), static_cast<UINT32>(img.width * 4));
    }
}

void MainWindow::OnPaint() {
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    UINT w = std::max<UINT>(1, rc.right - rc.left);
    UINT h = std::max<UINT>(1, rc.bottom - rc.top);
    clientW_ = static_cast<float>(w);
    clientH_ = static_cast<float>(h);

    if (!d2d_.CreateDeviceResources(hwnd_, w, h)) return;
    SyncPreviewBitmap();

    hits_.clear();
    auto* rt = d2d_.RT();
    rt->BeginDraw();
    rt->Clear(ThemeColors::BgCanvas);

    CaptureStats stats = controller_.GetStatsSnapshot();
    VhsStats vhsStats = vhsController_.GetStatsSnapshot();

    // Update smoothed VU meters
    for (int c = 0; c < 4; ++c) {
        float target = -60.0f;
        if (activeTab_ == CaptureMode::VhsCapture) {
            if (c < 2 && vhsStats.isMonitoring) target = vhsStats.peakDb[c];
        } else {
            target = stats.latestFrame.peakDb[c];
            if (!controller_.IsDeviceConnected() ||
                (lastDeckStatus_.mode != TransportMode::Playing && !stats.isRunning)) {
                target = -60.0f;
            }
        }
        if (target > smoothedVu_[c]) smoothedVu_[c] = target;
        else smoothedVu_[c] = std::max(-60.0f, smoothedVu_[c] - 2.2f);
        if (target > peakHoldVu_[c]) peakHoldVu_[c] = target;
        else peakHoldVu_[c] = std::max(-60.0f, peakHoldVu_[c] - 0.35f);
    }

    // 1. Header bar
    DrawHeader(clientW_);

    // 2. Main workspace split
    const float pad = 14.0f;
    const float topY = 66.0f;
    const float availH = clientH_ - topY - pad;
    const float rightW = std::clamp(clientW_ * 0.365f, 415.0f, 510.0f);
    const float leftW = clientW_ - rightW - pad * 3.0f;

    D2D1_RECT_F leftArea{ pad, topY, pad + leftW, topY + availH };
    D2D1_RECT_F rightArea{ leftArea.right + pad, topY, clientW_ - pad, topY + availH };

    if (activeTab_ == CaptureMode::VhsCapture) {
        DrawVhsLeftStage(leftArea, vhsStats);
    } else {
        DrawLeftStage(leftArea, stats, lastDeckStatus_);
    }
    DrawRightPanel(rightArea, stats);

    // 3. Overlays (Device dropdowns or Settings modal)
    if (showDeviceMenu_) DrawDeviceDropdownOverlay();
    if (showVhsVideoMenu_) DrawVhsVideoDropdownOverlay();
    if (showVhsAudioMenu_) DrawVhsAudioDropdownOverlay();
    if (showSettingsModal_) DrawSettingsModalOverlay(clientW_, clientH_);

    HRESULT hr = rt->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        if (previewBitmap_) { previewBitmap_->Release(); previewBitmap_ = nullptr; }
        d2d_.DiscardDeviceResources();
    }
}

void MainWindow::DrawHeader(float W) {
    D2D1_RECT_F hdr{ 0, 0, W, 56.0f };
    d2d_.RT()->FillRectangle(hdr, d2d_.Brush(ThemeColors::BgHeader));
    d2d_.RT()->DrawLine(D2D1::Point2F(0, 56.0f), D2D1::Point2F(W, 56.0f), d2d_.Brush(ThemeColors::Border), 1.0f);

    // Brand icon badge
    D2D1_RECT_F iconR{ 14, 12, 46, 44 };
    d2d_.FillRounded(iconR, 8.0f, activeTab_ == CaptureMode::VhsCapture ? ThemeColors::Amber : ThemeColors::AccentStrong);
    d2d_.DrawTextStr(activeTab_ == CaptureMode::VhsCapture ? L"AV" : L"DV", iconR, d2d_.FontHeading(), ThemeColors::TextPrimary,
        DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    d2d_.DrawTextStr(activeTab_ == CaptureMode::VhsCapture ? L"VHS Analog Capture" : L"MiniDV Transfer",
        { 56, 10, 232, 32 }, d2d_.FontTitle(), ThemeColors::TextPrimary);
    d2d_.DrawTextStr(activeTab_ == CaptureMode::VhsCapture ? L"RGB / RCA to USB Converter" : L"IEEE 1394  •  Re-imagined WinDV",
        { 56, 31, 240, 48 }, d2d_.FontSmall(), ThemeColors::TextMuted);

    // Mode Tabs (5 tabs)
    struct TabDef { CaptureMode mode; const wchar_t* label; const char* id; };
    const TabDef tabs[5] = {
        { CaptureMode::OneClickPreservation, L"1-Click Preserve", "tab_1click" },
        { CaptureMode::ClassicCapture,       L"Classic Capture",  "tab_classic" },
        { CaptureMode::RecordToDv,           L"Record to DV",     "tab_rec2dv" },
        { CaptureMode::AnalyzeAndSplit,      L"Analyze & Split",  "tab_analyze" },
        { CaptureMode::VhsCapture,           L"VHS Capture",      "tab_vhs" }
    };

    float tabX = 248.0f;
    float tabW = 104.0f;
    D2D1_RECT_F pillBg{ tabX - 4, 10, tabX + tabW * 5 + 20, 46 };
    d2d_.FillRounded(pillBg, 9.0f, ThemeColors::BgCanvas);
    d2d_.StrokeRounded(pillBg, 9.0f, ThemeColors::Border, 1.0f);

    for (int i = 0; i < 5; ++i) {
        D2D1_RECT_F tr{ tabX + i * (tabW + 4), 14, tabX + i * (tabW + 4) + tabW, 42 };
        bool isAct = (activeTab_ == tabs[i].mode);
        DrawButton(tabs[i].id, tr, tabs[i].label, [this, m = tabs[i].mode]() {
            if (activeTab_ == m) return;
            if (m == CaptureMode::VhsCapture) {
                if (!controller_.IsBusy()) controller_.StopMonitor();
                vhsController_.StartMonitor();
                vhsPreviewVersion_ = 0;
            } else if (activeTab_ == CaptureMode::VhsCapture) {
                if (!vhsController_.IsRecording()) vhsController_.StopMonitor();
                controller_.EnsureMonitorRunning();
                previewVersion_ = 0;
            }
            activeTab_ = m;
        }, false, false, isAct, true, 6.0f);
    }

    // Right side: Device Selector + Refresh + Settings
    float btnSettingsW = 86.0f;
    float btnRefW = 34.0f;
    float devW = std::clamp(W - (pillBg.right + 16.0f) - btnSettingsW - btnRefW - 30.0f, 140.0f, 300.0f);
    float rx = W - 14.0f;

    D2D1_RECT_F setR{ rx - btnSettingsW, 13, rx, 43 };
    DrawButton("btn_settings", setR, L"Settings", [this]() {
        showSettingsModal_ = !showSettingsModal_;
        showDeviceMenu_ = false;
        showVhsVideoMenu_ = false;
        showVhsAudioMenu_ = false;
    }, false, false, showSettingsModal_, true, 6.0f);

    rx = setR.left - 8.0f;
    D2D1_RECT_F refR{ rx - btnRefW, 13, rx, 43 };
    DrawButton("btn_refresh_dev", refR, L"↻", [this]() {
        if (activeTab_ == CaptureMode::VhsCapture) {
            vhsController_.RefreshDevices();
            vhsController_.RestartMonitorIfActive();
        } else {
            RefreshDeviceList(false);
            controller_.RunPreFlightChecks();
        }
    }, false, false, false, true, 6.0f);

    rx = refR.left - 8.0f;
    deviceBtnRect_ = { rx - devW, 13, rx, 43 };
    if (activeTab_ == CaptureMode::VhsCapture) {
        RegisterHit("btn_device_menu", deviceBtnRect_, [this]() {
            showVhsVideoMenu_ = !showVhsVideoMenu_;
            showVhsAudioMenu_ = false;
            showDeviceMenu_ = false;
            showSettingsModal_ = false;
        }, true);
        bool devHover = (hoveredId_ == "btn_device_menu");
        d2d_.FillRounded(deviceBtnRect_, 6.0f, devHover ? ThemeColors::BgControlHover : ThemeColors::BgControl);
        d2d_.StrokeRounded(deviceBtnRect_, 6.0f, showVhsVideoMenu_ ? ThemeColors::Accent : ThemeColors::Border, 1.0f);

        VhsVideoDevice vd = vhsController_.ActiveVideoDevice();
        D2D1_COLOR_F dotCol = vd.isSimulator ? ThemeColors::Amber : ThemeColors::Emerald;
        d2d_.RT()->FillEllipse(D2D1::Ellipse(D2D1::Point2F(deviceBtnRect_.left + 13, 28.0f), 4.5f, 4.5f), d2d_.Brush(dotCol));
        d2d_.DrawTextStr(vd.name.empty() ? L"No USB Capture Device" : vd.name,
            { deviceBtnRect_.left + 24, 13, deviceBtnRect_.right - 22, 43 },
            d2d_.FontBody(), ThemeColors::TextPrimary);
        d2d_.DrawTextStr(L"▾", { deviceBtnRect_.right - 20, 13, deviceBtnRect_.right - 6, 43 },
            d2d_.FontBody(), ThemeColors::TextSecondary, DWRITE_TEXT_ALIGNMENT_CENTER);
    } else {
        RegisterHit("btn_device_menu", deviceBtnRect_, [this]() {
            showDeviceMenu_ = !showDeviceMenu_;
            showVhsVideoMenu_ = false;
            showVhsAudioMenu_ = false;
            showSettingsModal_ = false;
        }, true);

        bool devHover = (hoveredId_ == "btn_device_menu");
        d2d_.FillRounded(deviceBtnRect_, 6.0f, devHover ? ThemeColors::BgControlHover : ThemeColors::BgControl);
        d2d_.StrokeRounded(deviceBtnRect_, 6.0f, showDeviceMenu_ ? ThemeColors::Accent : ThemeColors::Border, 1.0f);

        bool connected = controller_.IsDeviceConnected();
        DeviceInfo activeDev = controller_.ActiveDevice();
        D2D1_COLOR_F dotCol = connected ? (activeDev.isSimulator ? ThemeColors::Amber : ThemeColors::Emerald) : ThemeColors::Crimson;
        d2d_.RT()->FillEllipse(D2D1::Ellipse(D2D1::Point2F(deviceBtnRect_.left + 13, 28.0f), 4.5f, 4.5f), d2d_.Brush(dotCol));

        std::wstring devLabel = connected ? activeDev.name : L"No FireWire Device";
        d2d_.DrawTextStr(devLabel, { deviceBtnRect_.left + 24, 13, deviceBtnRect_.right - 22, 43 },
            d2d_.FontBody(), ThemeColors::TextPrimary);
        d2d_.DrawTextStr(L"▾", { deviceBtnRect_.right - 20, 13, deviceBtnRect_.right - 6, 43 },
            d2d_.FontBody(), ThemeColors::TextSecondary, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
}

void MainWindow::DrawLeftStage(const D2D1_RECT_F& area, const CaptureStats& stats, const DeckStatus& deck) {
    const float gap = 12.0f;
    const float transportH = 62.0f;
    const float timelineH = 148.0f;
    const float monitorH = std::max(260.0f, (area.bottom - area.top) - transportH - timelineH - gap * 2.0f);

    D2D1_RECT_F monCard{ area.left, area.top, area.right, area.top + monitorH };
    D2D1_RECT_F deckCard{ area.left, monCard.bottom + gap, area.right, monCard.bottom + gap + transportH };
    D2D1_RECT_F timeCard{ area.left, deckCard.bottom + gap, area.right, area.bottom };

    DrawVideoMonitor(monCard, stats, deck);
    DrawTransportBar(deckCard, stats, deck);
    DrawTimelineAndTelemetry(timeCard, stats);
}

void MainWindow::DrawVideoMonitor(const D2D1_RECT_F& card, const CaptureStats& stats, const DeckStatus& deck) {
    d2d_.FillRounded(card, 10.0f, ThemeColors::BgCard);
    d2d_.StrokeRounded(card, 10.0f, ThemeColors::Border, 1.0f);

    const float innerPad = 10.0f;
    const float toolbarH = 34.0f;
    const float vuW = 68.0f;

    D2D1_RECT_F well{ card.left + innerPad, card.top + innerPad, card.right - innerPad - vuW - 8.0f, card.bottom - toolbarH - 8.0f };
    D2D1_RECT_F vuArea{ well.right + 8.0f, well.top, card.right - innerPad, well.bottom };

    d2d_.FillRounded(well, 8.0f, ThemeColors::VideoWell);
    d2d_.StrokeRounded(well, 8.0f, ThemeColors::Border, 1.0f);

    const auto& cfg = controller_.Config();
    const auto& mf = stats.latestFrame;

    // Aspect-ratio-correct video viewport
    bool use16_9 = (cfg.aspectOverride == AspectOverride::Force_16_9) ||
                   (cfg.aspectOverride == AspectOverride::Auto && mf.aspect == AspectRatio::Ratio_16_9);
    float targetAr = use16_9 ? (16.0f / 9.0f) : (4.0f / 3.0f);
    float wellW = well.right - well.left - 4.0f;
    float wellH = well.bottom - well.top - 4.0f;
    float drawW = wellW;
    float drawH = drawW / targetAr;
    if (drawH > wellH) {
        drawH = wellH;
        drawW = drawH * targetAr;
    }
    float vx = well.left + (well.right - well.left - drawW) * 0.5f;
    float vy = well.top + (well.bottom - well.top - drawH) * 0.5f;
    D2D1_RECT_F videoRect{ vx, vy, vx + drawW, vy + drawH };

    if (!cfg.enableLivePreview) {
        d2d_.DrawTextStr(L"LIVE PREVIEW DISABLED  (Low-CPU Capture Mode)", well,
            d2d_.FontHeading(), ThemeColors::TextMuted, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    } else if (previewBitmap_) {
        d2d_.RT()->DrawBitmap(previewBitmap_, videoRect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        d2d_.RT()->DrawRectangle(videoRect, d2d_.Brush(D2D1::ColorF(1, 1, 1, 0.08f)), 1.0f);
    } else {
        // Standby monitor reticle
        d2d_.DrawTextStr(L"READY FOR DV SIGNAL", { well.left, well.top + wellH * 0.40f, well.right, well.top + wellH * 0.52f },
            d2d_.FontHeading(), ThemeColors::TextSecondary, DWRITE_TEXT_ALIGNMENT_CENTER);
        d2d_.DrawTextStr(L"Press PLAY on deck or launch 1-Click Preservation to view live FireWire video",
            { well.left + 20, well.top + wellH * 0.52f, well.right - 20, well.top + wellH * 0.64f },
            d2d_.FontBody(), ThemeColors::TextMuted, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // Optional OSD Overlay (Timecode, Recording Date, Format Badge, REC / BLANK pill)
    if (cfg.showOsdOverlay) {
        // Top-left status pill
        std::wstring badgeText = L"STANDBY";
        D2D1_COLOR_F badgeCol = ThemeColors::TextSecondary;
        if (stats.isRunning) {
            bool pulse = ((animTick_ / 12) % 2) == 0;
            badgeText = (stats.activeMode == CaptureMode::RecordToDv) ? L"● TX TO DV" :
                        (stats.activeMode == CaptureMode::AnalyzeAndSplit) ? L"● ANALYZING" :
                        (pulse ? L"● REC LIVE" : L"○ REC LIVE");
            badgeCol = ThemeColors::Crimson;
        } else if (deck.mode == TransportMode::Playing) {
            badgeText = L"▶ MONITOR";
            badgeCol = ThemeColors::Emerald;
        }

        D2D1_RECT_F bR{ well.left + 12, well.top + 10, well.left + 126, well.top + 34 };
        d2d_.FillRounded(bR, 6.0f, ThemeColors::OsdBg);
        d2d_.DrawTextStr(badgeText, bR, d2d_.FontMono(), badgeCol, DWRITE_TEXT_ALIGNMENT_CENTER);

        // Top-right format info pill
        std::wstring fmtStr = Utf8ToW(VideoStandardName(mf.standard)) + L"  •  " +
                              Utf8ToW(TapeFormatName(mf.format)) + L"  •  " +
                              (use16_9 ? L"16:9" : L"4:3");
        D2D1_RECT_F fR{ well.right - 340, well.top + 10, well.right - 12, well.top + 34 };
        d2d_.FillRounded(fR, 6.0f, ThemeColors::OsdBg);
        d2d_.DrawTextStr(fmtStr, { fR.left + 8, fR.top, fR.right - 8, fR.bottom },
            d2d_.FontMonoSmall(), ThemeColors::Accent, DWRITE_TEXT_ALIGNMENT_TRAILING);

        // Blank tape or dropout live alert pill (top center)
        if (mf.isBlank && (stats.isRunning || deck.mode == TransportMode::Playing)) {
            D2D1_RECT_F blkR{ well.left + wellW * 0.5f - 105, well.top + 10, well.left + wellW * 0.5f + 105, well.top + 34 };
            d2d_.FillRounded(blkR, 6.0f, ThemeColors::AmberSoft);
            d2d_.StrokeRounded(blkR, 6.0f, ThemeColors::Amber, 1.0f);
            d2d_.DrawTextStr(L"BLANK TAPE — RIDING THROUGH", blkR, d2d_.FontMonoSmall(), ThemeColors::Amber, DWRITE_TEXT_ALIGNMENT_CENTER);
        } else if (mf.concealedVideoBlocks > 0) {
            D2D1_RECT_F errR{ well.left + wellW * 0.5f - 110, well.top + 10, well.left + wellW * 0.5f + 110, well.top + 34 };
            d2d_.FillRounded(errR, 6.0f, ThemeColors::CrimsonSoft);
            d2d_.StrokeRounded(errR, 6.0f, ThemeColors::Crimson, 1.0f);
            d2d_.DrawTextStr(L"DROPOUT: " + std::to_wstring(mf.concealedVideoBlocks) + L" STA BLOCKS",
                errR, d2d_.FontMonoSmall(), ThemeColors::Crimson, DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        // Bottom-left SMPTE Timecode & Bottom-right MiniDV Recording Date
        std::wstring tcStr = L"TC  " + Utf8ToW(mf.timecode.valid ? mf.timecode.ToString() : deck.timecode.ToString());
        std::wstring dtStr = L"REC " + Utf8ToW(mf.recDateTime.ToDisplayString());
        D2D1_RECT_F tcR{ well.left + 12, well.bottom - 38, well.left + 178, well.bottom - 10 };
        D2D1_RECT_F dtR{ well.right - 224, well.bottom - 38, well.right - 12, well.bottom - 10 };
        d2d_.FillRounded(tcR, 6.0f, ThemeColors::OsdBg);
        d2d_.FillRounded(dtR, 6.0f, ThemeColors::OsdBg);
        d2d_.DrawTextStr(tcStr, { tcR.left + 10, tcR.top, tcR.right - 8, tcR.bottom }, d2d_.FontMono(), ThemeColors::TextPrimary);
        d2d_.DrawTextStr(dtStr, { dtR.left + 8, dtR.top, dtR.right - 10, dtR.bottom }, d2d_.FontMono(), ThemeColors::TextSecondary, DWRITE_TEXT_ALIGNMENT_TRAILING);
    }

    // Audio VU meters right beside video well
    DrawAudioMeters(vuArea, mf);

    // Monitor Bottom Toolbar
    float ty = card.bottom - toolbarH - 2.0f;
    float tx = card.left + innerPad;
    DrawButton("mon_preview", { tx, ty, tx + 114, ty + 26 },
        cfg.enableLivePreview ? L"Preview: ON" : L"Preview: OFF",
        [this]() { controller_.Config().enableLivePreview = !controller_.Config().enableLivePreview; },
        false, false, cfg.enableLivePreview, true, 5.0f);
    tx += 120;

    std::wstring arLbl = (cfg.aspectOverride == AspectOverride::Auto) ? L"Aspect: Auto" :
                         (cfg.aspectOverride == AspectOverride::Force_4_3 ? L"Aspect: 4:3" : L"Aspect: 16:9");
    DrawButton("mon_aspect", { tx, ty, tx + 108, ty + 26 }, arLbl, [this]() {
        int v = (static_cast<int>(controller_.Config().aspectOverride) + 1) % 3;
        controller_.Config().aspectOverride = static_cast<AspectOverride>(v);
    }, false, false, false, true, 5.0f);
    tx += 114;

    std::wstring diLbl = (cfg.deinterlace == DeinterlaceMode::Blend) ? L"Deint: Blend" :
                         (cfg.deinterlace == DeinterlaceMode::BobTopField ? L"Deint: Bob" : L"Deint: Off");
    DrawButton("mon_deint", { tx, ty, tx + 110, ty + 26 }, diLbl, [this]() {
        int v = (static_cast<int>(controller_.Config().deinterlace) + 1) % 3;
        controller_.Config().deinterlace = static_cast<DeinterlaceMode>(v);
    }, false, false, false, true, 5.0f);
    tx += 116;

    DrawButton("mon_osd", { tx, ty, tx + 86, ty + 26 },
        cfg.showOsdOverlay ? L"OSD: ON" : L"OSD: OFF",
        [this]() { controller_.Config().showOsdOverlay = !controller_.Config().showOsdOverlay; },
        false, false, cfg.showOsdOverlay, true, 5.0f);

    // Audio format summary on right side of toolbar
    std::wstring audInfo = std::to_wstring(mf.audio.sampleRate / 1000) + L" kHz  •  " +
                           std::to_wstring(mf.audio.bitDepth) + L"-bit  •  " +
                           std::to_wstring(mf.audio.channels) + L" ch";
    d2d_.DrawTextStr(audInfo, { tx + 96, ty, card.right - innerPad, ty + 26 },
        d2d_.FontMonoSmall(), ThemeColors::TextMuted, DWRITE_TEXT_ALIGNMENT_TRAILING);
}

void MainWindow::DrawAudioMeters(const D2D1_RECT_F& area, const DvFrameMetadata& meta) {
    d2d_.FillRounded(area, 8.0f, ThemeColors::VideoWell);
    d2d_.StrokeRounded(area, 8.0f, ThemeColors::Border, 1.0f);

    int chCount = (meta.audio.channels >= 4 && controller_.Config().prefer4ChannelAudio) ? 4 : 2;
    d2d_.DrawTextStr(L"dBFS", { area.left, area.top + 4, area.right, area.top + 20 },
        d2d_.FontMonoSmall(), ThemeColors::TextMuted, DWRITE_TEXT_ALIGNMENT_CENTER);

    float meterTop = area.top + 22.0f;
    float meterBot = area.bottom - 20.0f;
    float meterH = std::max(40.0f, meterBot - meterTop);
    float totalW = (area.right - area.left) - 16.0f;
    float barGap = 5.0f;
    float barW = (totalW - barGap * (chCount - 1)) / chCount;
    const int segments = 20;
    float segH = (meterH - (segments - 1) * 2.0f) / segments;

    for (int c = 0; c < chCount; ++c) {
        float x0 = area.left + 8.0f + c * (barW + barGap);
        float norm = std::clamp((smoothedVu_[c] + 60.0f) / 60.0f, 0.0f, 1.0f);
        float peakNorm = std::clamp((peakHoldVu_[c] + 60.0f) / 60.0f, 0.0f, 1.0f);
        int litSegs = static_cast<int>(std::round(norm * segments));
        int peakSeg = static_cast<int>(std::round(peakNorm * segments)) - 1;

        for (int s = 0; s < segments; ++s) {
            float sy = meterBot - (s + 1) * segH - s * 2.0f;
            D2D1_RECT_F sr{ x0, sy, x0 + barW, sy + segH };
            D2D1_COLOR_F segCol = ThemeColors::BgControl;
            if (s < litSegs || s == peakSeg) {
                if (s >= 17) segCol = ThemeColors::Crimson;
                else if (s >= 13) segCol = ThemeColors::Amber;
                else segCol = ThemeColors::Emerald;
            }
            d2d_.FillRounded(sr, 1.5f, segCol);
        }

        wchar_t chLbl[8];
        if (chCount == 2) swprintf_s(chLbl, L"%c", c == 0 ? L'L' : L'R');
        else swprintf_s(chLbl, L"%d", c + 1);
        d2d_.DrawTextStr(chLbl, { x0, meterBot + 2, x0 + barW, area.bottom - 2 },
            d2d_.FontMonoSmall(), ThemeColors::TextSecondary, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
}

void MainWindow::DrawTransportBar(const D2D1_RECT_F& card, const CaptureStats& stats, const DeckStatus& deck) {
    d2d_.FillRounded(card, 10.0f, ThemeColors::BgCard);
    d2d_.StrokeRounded(card, 10.0f, ThemeColors::Border, 1.0f);

    bool ctrlOn = controller_.Config().enableDeviceControl && controller_.IsDeviceConnected() && !stats.isRunning;
    float x = card.left + 12.0f;
    float y = card.top + 13.0f;
    float bh = 36.0f;

    DrawButton("deck_rew",  { x, y, x + 56, y + bh }, L"⏮ REW",  [this]() { controller_.DeckRewind(); }, false, false, deck.mode == TransportMode::Rewind, ctrlOn);
    x += 62;
    DrawButton("deck_stpb", { x, y, x + 42, y + bh }, L"◀|",     [this]() { controller_.DeckStep(-1); }, false, false, false, ctrlOn);
    x += 48;
    DrawButton("deck_play", { x, y, x + 68, y + bh }, L"▶ PLAY", [this]() { controller_.DeckPlay(); }, false, false, deck.mode == TransportMode::Playing, ctrlOn);
    x += 74;
    DrawButton("deck_paus", { x, y, x + 50, y + bh }, L"⏸",      [this]() { controller_.DeckPause(); }, false, false, deck.mode == TransportMode::Paused, ctrlOn);
    x += 56;
    DrawButton("deck_stop", { x, y, x + 64, y + bh }, L"⏹ STOP", [this]() { controller_.DeckStop(); }, false, false, deck.mode == TransportMode::Stopped, ctrlOn);
    x += 70;
    DrawButton("deck_stpf", { x, y, x + 42, y + bh }, L"|▶",     [this]() { controller_.DeckStep(+1); }, false, false, false, ctrlOn);
    x += 48;
    DrawButton("deck_ff",   { x, y, x + 54, y + bh }, L"FF ⏭",   [this]() { controller_.DeckFastForward(); }, false, false, deck.mode == TransportMode::FastForward, ctrlOn);
    x += 66;

    // Right side: Deck status & timecode
    std::wstring deckState = Utf8ToW(TransportModeName(deck.mode));
    D2D1_RECT_F stPill{ card.right - 224, y + 4, card.right - 134, y + bh - 4 };
    D2D1_COLOR_F stCol = (deck.mode == TransportMode::Playing) ? ThemeColors::Emerald :
                         (deck.mode == TransportMode::Recording) ? ThemeColors::Crimson : ThemeColors::TextSecondary;
    d2d_.FillRounded(stPill, 6.0f, ThemeColors::BgCanvas);
    d2d_.StrokeRounded(stPill, 6.0f, ThemeColors::Border, 1.0f);
    d2d_.DrawTextStr(deckState, stPill, d2d_.FontMonoSmall(), stCol, DWRITE_TEXT_ALIGNMENT_CENTER);

    D2D1_RECT_F tcBox{ card.right - 126, y + 2, card.right - 12, y + bh - 2 };
    d2d_.DrawTextStr(Utf8ToW(deck.timecode.ToString()), tcBox, d2d_.FontMonoLarge(), ThemeColors::Accent,
        DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

void MainWindow::DrawTimelineAndTelemetry(const D2D1_RECT_F& card, const CaptureStats& stats) {
    d2d_.FillRounded(card, 10.0f, ThemeColors::BgCard);
    d2d_.StrokeRounded(card, 10.0f, ThemeColors::Border, 1.0f);

    float pad = 12.0f;
    d2d_.DrawTextStr(L"DVRESCUE-STYLE TAPE HEALTH & SCENE TIMELINE",
        { card.left + pad, card.top + 8, card.left + 320, card.top + 26 },
        d2d_.FontSmall(), ThemeColors::TextSecondary);

    // Legend right-aligned
    d2d_.DrawTextStr(L"■ Clean   ■ Error/STA   ■ Blank   | Scene Cut",
        { card.right - 360, card.top + 8, card.right - pad, card.top + 26 },
        d2d_.FontMonoSmall(), ThemeColors::TextMuted, DWRITE_TEXT_ALIGNMENT_TRAILING);

    // Timeline bar
    D2D1_RECT_F tlRect{ card.left + pad, card.top + 30, card.right - pad, card.top + 68 };
    d2d_.FillRounded(tlRect, 6.0f, ThemeColors::BgCanvas);
    d2d_.StrokeRounded(tlRect, 6.0f, ThemeColors::Border, 1.0f);

    auto buckets = controller_.GetLiveTimelineSnapshot(240);
    if (!buckets.empty()) {
        float bw = (tlRect.right - tlRect.left - 4.0f) / static_cast<float>(buckets.size());
        for (size_t i = 0; i < buckets.size(); ++i) {
            const auto& bk = buckets[i];
            float bx = tlRect.left + 2.0f + i * bw;
            D2D1_RECT_F seg{ bx, tlRect.top + 3.0f, bx + std::max(1.5f, bw), tlRect.bottom - 3.0f };

            D2D1_COLOR_F col = ThemeColors::Emerald;
            if (bk.errorFrames > 0) {
                col = (bk.concealedBlocks > 15) ? ThemeColors::Crimson : ThemeColors::Amber;
            } else if (bk.blankFrames >= bk.totalFrames && bk.totalFrames > 0) {
                col = ThemeColors::BorderLight;
            }
            d2d_.RT()->FillRectangle(seg, d2d_.Brush(col));

            if (bk.hasSceneCut) {
                d2d_.RT()->DrawLine(D2D1::Point2F(bx, tlRect.top), D2D1::Point2F(bx, tlRect.bottom),
                    d2d_.Brush(ThemeColors::Accent), 2.0f);
            }
        }
    } else {
        d2d_.DrawTextStr(L"Timeline populates live during capture or when analyzing an existing DV file",
            tlRect, d2d_.FontSmall(), ThemeColors::TextMuted, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // Live Telemetry Strip (6 compact KPI tiles)
    float tileY = tlRect.bottom + 10.0f;
    float tileH = card.bottom - tileY - 10.0f;
    float totalW = (card.right - card.left) - pad * 2.0f;
    float gap = 8.0f;
    float tileW = (totalW - gap * 5.0f) / 6.0f;

    struct Kpi { std::wstring label; std::wstring val; D2D1_COLOR_F col; float barRatio; };
    wchar_t rateBuf[32], bufStr[32], diskStr[32];
    swprintf_s(rateBuf, L"%.1f MB/s", stats.dataRateMBps);
    swprintf_s(bufStr, L"%d/%d", stats.bufferUsedFrames, std::max(1, stats.bufferCapacityFrames));
    swprintf_s(diskStr, L"%.1f GB", stats.freeDiskSpaceGB);

    Kpi kpis[6] = {
        { L"CAPTURED", std::to_wstring(stats.capturedFrames) + L" fr", ThemeColors::TextPrimary, -1.0f },
        { L"DROPPED",  std::to_wstring(stats.droppedFrames),
          stats.droppedFrames == 0 ? ThemeColors::Emerald : ThemeColors::Crimson, -1.0f },
        { L"STA / ERR", std::to_wstring(stats.errorFrames) + L" fr",
          stats.errorFrames == 0 ? ThemeColors::Emerald : ThemeColors::Amber, -1.0f },
        { L"RAM BUFFER", bufStr, ThemeColors::Accent,
          std::clamp(static_cast<float>(stats.bufferUsedFrames) / std::max(1, stats.bufferCapacityFrames), 0.0f, 1.0f) },
        { L"SIZE / RATE", stats.bytesWritten > 0 ? FormatBytesHuman(stats.bytesWritten) : rateBuf,
          ThemeColors::TextPrimary, -1.0f },
        { L"SCENES / DISK", std::to_wstring(stats.scenesDetected) + L" • " + diskStr, ThemeColors::TextPrimary, -1.0f }
    };

    for (int i = 0; i < 6; ++i) {
        D2D1_RECT_F tr{ card.left + pad + i * (tileW + gap), tileY, card.left + pad + i * (tileW + gap) + tileW, tileY + tileH };
        d2d_.FillRounded(tr, 6.0f, ThemeColors::BgCanvas);
        d2d_.StrokeRounded(tr, 6.0f, ThemeColors::Border, 1.0f);
        d2d_.DrawTextStr(kpis[i].label, { tr.left + 8, tr.top + 5, tr.right - 6, tr.top + 20 },
            d2d_.FontMonoSmall(), ThemeColors::TextMuted);
        d2d_.DrawTextStr(kpis[i].val, { tr.left + 8, tr.top + 22, tr.right - 6, tr.bottom - (kpis[i].barRatio >= 0 ? 10 : 4) },
            d2d_.FontMono(), kpis[i].col);

        if (kpis[i].barRatio >= 0.0f) {
            D2D1_RECT_F br{ tr.left + 8, tr.bottom - 8, tr.right - 8, tr.bottom - 4 };
            d2d_.FillRounded(br, 2.0f, ThemeColors::BgControl);
            D2D1_RECT_F bf{ br.left, br.top, br.left + (br.right - br.left) * kpis[i].barRatio, br.bottom };
            d2d_.FillRounded(bf, 2.0f, kpis[i].barRatio > 0.75f ? ThemeColors::Crimson : ThemeColors::Accent);
        }
    }
}

void MainWindow::DrawRightPanel(const D2D1_RECT_F& area, const CaptureStats& stats) {
    const float gap = 12.0f;
    const float logH = 148.0f;
    D2D1_RECT_F mainCard{ area.left, area.top, area.right, area.bottom - logH - gap };
    D2D1_RECT_F logCard{ area.left, mainCard.bottom + gap, area.right, area.bottom };

    d2d_.FillRounded(mainCard, 10.0f, ThemeColors::BgCard);
    d2d_.StrokeRounded(mainCard, 10.0f, ThemeColors::Border, 1.0f);

    D2D1_RECT_F inner{ mainCard.left + 14, mainCard.top + 12, mainCard.right - 14, mainCard.bottom - 12 };
    switch (activeTab_) {
    case CaptureMode::OneClickPreservation: DrawOneClickPanel(inner, stats); break;
    case CaptureMode::ClassicCapture:       DrawClassicCapturePanel(inner, stats); break;
    case CaptureMode::RecordToDv:           DrawRecordToDvPanel(inner, stats); break;
    case CaptureMode::AnalyzeAndSplit:      DrawAnalyzePanel(inner, stats); break;
    case CaptureMode::VhsCapture:           DrawVhsCapturePanel(inner, vhsController_.GetStatsSnapshot()); break;
    }

    DrawLogCard(logCard);
}

void MainWindow::DrawOneClickPanel(const D2D1_RECT_F& a, const CaptureStats& stats) {
    auto& cfg = controller_.Config();
    float y = a.top;

    d2d_.DrawTextStr(L"1-Click Automated Tape Preservation", { a.left, y, a.right, y + 24 },
        d2d_.FontTitle(), ThemeColors::TextPrimary);
    y += 24;
    d2d_.DrawTextStr(L"Rewind → Signal Lock → Continuous Master → DVRescue Report → Scene Split",
        { a.left, y, a.right, y + 18 }, d2d_.FontSmall(), ThemeColors::TextMuted);
    y += 26;

    // Destination folder + Tape Name row
    D2D1_RECT_F dirBox{ a.left, y, a.right - 134, y + 30 };
    d2d_.FillRounded(dirBox, 6.0f, ThemeColors::BgCanvas);
    d2d_.StrokeRounded(dirBox, 6.0f, ThemeColors::Border, 1.0f);
    d2d_.DrawTextStr(ShortenPath(cfg.outputFolder, 34), { dirBox.left + 8, dirBox.top, dirBox.right - 8, dirBox.bottom },
        d2d_.FontMonoSmall(), ThemeColors::TextSecondary);
    DrawButton("oc_browse", { dirBox.right + 6, y, dirBox.right + 72, y + 30 }, L"Folder", [this]() {
        if (BrowseForFolder(controller_.Config().outputFolder)) controller_.RunPreFlightChecks();
    });
    DrawButton("oc_open", { dirBox.right + 78, y, a.right, y + 30 }, L"Open", [this]() {
        OpenFolderInExplorer(controller_.Config().outputFolder);
    });
    y += 36;

    // Tape Base Name + live filename preview
    D2D1_RECT_F nameBox{ a.left, y, a.left + 150, y + 28 };
    DrawButton("oc_rename", nameBox, L"Tape: " + cfg.baseFilename, [this]() {
        PromptTextInput(L"Tape Name", L"Enter clean tape base name (no trailing dots):", controller_.Config().baseFilename);
    });
    DvDateTime sampleDt{ true, 2004, 7, 18, 14, 22, 10 };
    std::wstring previewFile = cfg.FormatOutputFilename(sampleDt, 1, true, cfg.containerFormat);
    d2d_.DrawTextStr(L"→ " + previewFile, { nameBox.right + 8, y, a.right, y + 28 },
        d2d_.FontMonoSmall(), ThemeColors::Accent);
    y += 36;

    // Format selector pills
    struct FmtBtn { ContainerFormat f; const wchar_t* lbl; const char* id; };
    const FmtBtn fmts[4] = {
        { ContainerFormat::AviType2, L"Type-2 AVI", "oc_f2" },
        { ContainerFormat::AviType1, L"Type-1 AVI", "oc_f1" },
        { ContainerFormat::RawDv,    L"Raw .dv",    "oc_fdv" },
        { ContainerFormat::Mpeg2Ts,  L"HDV .m2t",   "oc_fts" }
    };
    float fw = (a.right - a.left - 18.0f) / 4.0f;
    for (int i = 0; i < 4; ++i) {
        D2D1_RECT_F fr{ a.left + i * (fw + 6), y, a.left + i * (fw + 6) + fw, y + 28 };
        DrawButton(fmts[i].id, fr, fmts[i].lbl, [this, f = fmts[i].f]() {
            controller_.Config().containerFormat = f;
            controller_.RunPreFlightChecks();
        }, false, false, cfg.containerFormat == fmts[i].f, !stats.isRunning, 5.0f);
    }
    y += 38;

    // Pre-Flight Readiness Checklist Card
    auto checks = controller_.GetPreFlightSnapshot();
    float pfH = 110.0f;
    D2D1_RECT_F pfCard{ a.left, y, a.right, y + pfH };
    d2d_.FillRounded(pfCard, 8.0f, ThemeColors::BgCanvas);
    d2d_.StrokeRounded(pfCard, 8.0f, ThemeColors::Border, 1.0f);

    d2d_.DrawTextStr(L"PRE-FLIGHT CHECKLIST", { pfCard.left + 10, pfCard.top + 5, pfCard.right - 80, pfCard.top + 20 },
        d2d_.FontMonoSmall(), ThemeColors::TextMuted);
    DrawButton("oc_recheck", { pfCard.right - 74, pfCard.top + 3, pfCard.right - 6, pfCard.top + 22 },
        L"Re-check", [this]() { controller_.RunPreFlightChecks(); }, false, false, false, true, 4.0f);

    float cy = pfCard.top + 23.0f;
    for (size_t i = 0; i < std::min<size_t>(checks.size(), 5); ++i) {
        const auto& c = checks[i];
        D2D1_COLOR_F sc = ThemeColors::Emerald;
        const wchar_t* sym = L"✓";
        if (c.status == PreFlightItem::Status::Warn) { sc = ThemeColors::Amber; sym = L"!"; }
        else if (c.status == PreFlightItem::Status::Fail) { sc = ThemeColors::Crimson; sym = L"✕"; }
        d2d_.DrawTextStr(sym, { pfCard.left + 10, cy, pfCard.left + 26, cy + 16 }, d2d_.FontMono(), sc);
        d2d_.DrawTextStr(c.label + L":", { pfCard.left + 26, cy, pfCard.left + 160, cy + 16 }, d2d_.FontSmall(), ThemeColors::TextPrimary);
        d2d_.DrawTextStr(c.detail, { pfCard.left + 162, cy, pfCard.right - 8, cy + 16 }, d2d_.FontSmall(), ThemeColors::TextSecondary);
        cy += 16.5f;
    }
    y = pfCard.bottom + 8.0f;

    // Automation Toggles
    const float rowH = 23.0f;
    DrawToggleRow("oc_t_rew",   { a.left, y, a.right, y + rowH }, L"Auto-rewind & PAL/NTSC signal lock probe", cfg.autoRewindBeforeCapture,
        [this]() { controller_.Config().autoRewindBeforeCapture = !controller_.Config().autoRewindBeforeCapture; controller_.Config().signalLockProbeBeforeCapture = controller_.Config().autoRewindBeforeCapture; });
    y += rowH;
    DrawToggleRow("oc_t_blank", { a.left, y, a.right, y + rowH }, L"Ride smoothly through blank tape sections", cfg.rideThroughBlankTape,
        [this]() { controller_.Config().rideThroughBlankTape = !controller_.Config().rideThroughBlankTape; });
    y += rowH;
    DrawToggleRow("oc_t_date",  { a.left, y, a.right, y + rowH }, L"Stamp MiniDV recording date on files", cfg.applyRecordingDateTimestamp,
        [this]() { controller_.Config().applyRecordingDateTimestamp = !controller_.Config().applyRecordingDateTimestamp; });
    y += rowH;
    DrawToggleRow("oc_t_split", { a.left, y, a.right, y + rowH }, L"Auto-split lossless scenes & DVRescue report", cfg.autoSplitScenesAfterMaster,
        [this]() { controller_.Config().autoSplitScenesAfterMaster = !controller_.Config().autoSplitScenesAfterMaster; controller_.RunPreFlightChecks(); });
    y += rowH;
    DrawToggleRow("oc_t_rew2",  { a.left, y, a.right, y + rowH }, L"Auto-rewind tape upon completion", cfg.autoRewindOnComplete,
        [this]() { controller_.Config().autoRewindOnComplete = !controller_.Config().autoRewindOnComplete; });
    y += rowH;
    {
        bool gpReady = controller_.IsGooglePhotosSignedIn() && !cfg.googleClientId.empty();
        float chipW = 104.0f;
        DrawToggleRow("oc_t_gp", { a.left, y, a.right - chipW - 6.0f, y + rowH }, L"Upload scene clips to Google Photos", cfg.uploadScenesToGooglePhotos,
            [this]() {
                controller_.Config().uploadScenesToGooglePhotos = !controller_.Config().uploadScenesToGooglePhotos;
                if (controller_.Config().uploadScenesToGooglePhotos && !controller_.Config().autoSplitScenesAfterMaster) {
                    controller_.Config().autoSplitScenesAfterMaster = true;
                }
                controller_.RunPreFlightChecks();
            });
        std::wstring chipLbl = gpReady
            ? (cfg.googlePhotosCreateAlbum
                ? (cfg.googlePhotosAlbumName.empty() ? L"Album: Auto" : ShortenPath(L"Album: " + cfg.googlePhotosAlbumName, 14))
                : L"No Album")
            : L"Setup...";
        DrawButton("oc_gp_cfg", { a.right - chipW, y + 1.0f, a.right, y + rowH - 1.0f }, chipLbl, [this, gpReady]() {
            if (!gpReady) {
                showSettingsModal_ = true;
                showDeviceMenu_ = false;
            } else {
                std::wstring cur = controller_.Config().googlePhotosAlbumName;
                if (PromptTextInput(L"Google Photos Album Name",
                        L"Album name for uploaded scenes (leave blank for Auto = Tape Name):", cur, true)) {
                    controller_.Config().googlePhotosAlbumName = cur;
                    controller_.Config().googlePhotosCreateAlbum = true;
                }
            }
        }, false, false, false, true, 4.0f);
    }

    // Bottom Stage Banner & Big Hero CTA Button
    float ctaH = 44.0f;
    D2D1_RECT_F ctaR{ a.left, a.bottom - ctaH, a.right, a.bottom };
    D2D1_RECT_F stR{ a.left, ctaR.top - 42.0f, a.right, ctaR.top - 8.0f };

    d2d_.FillRounded(stR, 6.0f, ThemeColors::BgCanvas);
    d2d_.StrokeRounded(stR, 6.0f, ThemeColors::Border, 1.0f);
    std::wstring stageHdr = Utf8ToW(OneClickStageName(stats.stage));
    if (!stats.stageMessage.empty()) stageHdr += L"  —  " + stats.stageMessage;
    d2d_.DrawTextStr(stageHdr, { stR.left + 10, stR.top + 2, stR.right - 10, stR.bottom - 10 },
        d2d_.FontSmall(), stats.stage == OneClickStage::Completed ? ThemeColors::Emerald : ThemeColors::TextPrimary);

    // Stage progress bar
    float stageProg = 0.0f;
    if (stats.stage == OneClickStage::Completed) stageProg = 1.0f;
    else if (stats.isRunning) {
        int sIdx = std::clamp(static_cast<int>(stats.stage), 1, 9);
        stageProg = std::min(0.95f, static_cast<float>(sIdx) / 9.0f);
    }
    D2D1_RECT_F pTrack{ stR.left + 10, stR.bottom - 8, stR.right - 10, stR.bottom - 4 };
    d2d_.FillRounded(pTrack, 2.0f, ThemeColors::BgControl);
    if (stageProg > 0.0f) {
        d2d_.FillRounded({ pTrack.left, pTrack.top, pTrack.left + (pTrack.right - pTrack.left) * stageProg, pTrack.bottom },
            2.0f, stats.stage == OneClickStage::Completed ? ThemeColors::Emerald : ThemeColors::Accent);
    }

    if (stats.isRunning) {
        DrawButton("oc_stop", ctaR, L"⏹  Stop & Finalize Safely", [this]() {
            controller_.StopActiveWorkflow();
        }, false, true, false, true, 8.0f);
    } else {
        DrawButton("oc_start", ctaR, L"▶  Start 1-Click Tape Preservation", [this]() {
            controller_.StartOneClickPreservation();
        }, true, false, false, controller_.IsDeviceConnected(), 8.0f);
    }
}

void MainWindow::DrawClassicCapturePanel(const D2D1_RECT_F& a, const CaptureStats& stats) {
    auto& cfg = controller_.Config();
    float y = a.top;

    d2d_.DrawTextStr(L"Classic WinDV Capture", { a.left, y, a.right, y + 24 }, d2d_.FontTitle(), ThemeColors::TextPrimary);
    y += 24;
    d2d_.DrawTextStr(L"Direct 1:1 FireWire capture with WinDV Config controls (fixed naming & >4GB safe)",
        { a.left, y, a.right, y + 18 }, d2d_.FontSmall(), ThemeColors::TextMuted);
    y += 28;

    // Folder & Naming
    D2D1_RECT_F dirBox{ a.left, y, a.right - 74, y + 30 };
    d2d_.FillRounded(dirBox, 6.0f, ThemeColors::BgCanvas);
    d2d_.StrokeRounded(dirBox, 6.0f, ThemeColors::Border, 1.0f);
    d2d_.DrawTextStr(ShortenPath(cfg.outputFolder, 38), { dirBox.left + 8, dirBox.top, dirBox.right - 8, dirBox.bottom },
        d2d_.FontMonoSmall(), ThemeColors::TextSecondary);
    DrawButton("cl_browse", { dirBox.right + 6, y, a.right, y + 30 }, L"Folder", [this]() {
        BrowseForFolder(controller_.Config().outputFolder);
    });
    y += 36;

    DrawButton("cl_tpl", { a.left, y, a.right, y + 28 }, L"Template: " + cfg.filenameTemplate + L"   (Click to edit)", [this]() {
        PromptTextInput(L"Filename Template", L"Tokens: {base}, {date}, {time}, {index}", controller_.Config().filenameTemplate);
    });
    y += 36;

    // Container format pills
    struct FmtBtn { ContainerFormat f; const wchar_t* lbl; const char* id; };
    const FmtBtn fmts[4] = {
        { ContainerFormat::AviType2, L"Type-2 AVI", "cl_f2" },
        { ContainerFormat::AviType1, L"Type-1 AVI", "cl_f1" },
        { ContainerFormat::RawDv,    L"Raw .dv",    "cl_fdv" },
        { ContainerFormat::Mpeg2Ts,  L"HDV .m2t",   "cl_fts" }
    };
    float fw = (a.right - a.left - 18.0f) / 4.0f;
    for (int i = 0; i < 4; ++i) {
        D2D1_RECT_F fr{ a.left + i * (fw + 6), y, a.left + i * (fw + 6) + fw, y + 28 };
        DrawButton(fmts[i].id, fr, fmts[i].lbl, [this, f = fmts[i].f]() {
            controller_.Config().containerFormat = f;
        }, false, false, cfg.containerFormat == fmts[i].f, !stats.isRunning, 5.0f);
    }
    y += 38;

    // Classic WinDV numeric steppers
    const float rowH = 34.0f;
    std::wstring discStr = (cfg.discontinuityThresholdSec == 0) ? L"0 (Off)" : (std::to_wstring(cfg.discontinuityThresholdSec) + L" s");
    DrawStepperRow("cl_disc", { a.left, y, a.right, y + rowH }, L"Discontinuity threshold", discStr,
        [this]() { auto& d = controller_.Config().discontinuityThresholdSec; d = (d <= 1) ? 0 : (d <= 5 ? d - 1 : d - 5); },
        [this]() { auto& d = controller_.Config().discontinuityThresholdSec; d = (d < 5) ? d + 1 : std::min(60, d + 5); });
    y += rowH;

    std::wstring maxFrStr = (cfg.maxAviFrames >= 1000000) ? L"1,000,000" : std::to_wstring(cfg.maxAviFrames);
    DrawStepperRow("cl_maxf", { a.left, y, a.right, y + rowH }, L"Max AVI size (frames)", maxFrStr,
        [this]() {
            auto& m = controller_.Config().maxAviFrames;
            if (m > 500000) m = 500000;
            else if (m > 100000) m = 100000;
            else if (m > 22500) m = 22500;
            else m = 1500;
        },
        [this]() {
            auto& m = controller_.Config().maxAviFrames;
            if (m < 22500) m = 22500;
            else if (m < 100000) m = 100000;
            else if (m < 500000) m = 500000;
            else m = 1000000;
        });
    y += rowH;

    DrawStepperRow("cl_nth", { a.left, y, a.right, y + rowH }, L"Every N-th frame", std::to_wstring(cfg.everyNthFrame),
        [this]() { auto& n = controller_.Config().everyNthFrame; if (n > 1) n--; },
        [this]() { auto& n = controller_.Config().everyNthFrame; if (n < 60) n++; });
    y += rowH;

    DrawStepperRow("cl_buf", { a.left, y, a.right, y + rowH }, L"RAM ring buffer (frames)", std::to_wstring(cfg.ringBufferFrames),
        [this]() { auto& b = controller_.Config().ringBufferFrames; b = std::max(32, b - 64); },
        [this]() { auto& b = controller_.Config().ringBufferFrames; b = std::min(2048, b + 64); });
    y += rowH + 6;

    DrawToggleRow("cl_devc", { a.left, y, a.right, y + 28 }, L"AV/C Device Control (auto-play / stop)", cfg.enableDeviceControl,
        [this]() { controller_.Config().enableDeviceControl = !controller_.Config().enableDeviceControl; });
    y += 28;
    DrawToggleRow("cl_4ch",  { a.left, y, a.right, y + 28 }, L"Capture 4-channel audio (DVCPRO50 / 32kHz)", cfg.prefer4ChannelAudio,
        [this]() { controller_.Config().prefer4ChannelAudio = !controller_.Config().prefer4ChannelAudio; });
    y += 28;
    DrawToggleRow("cl_ts",   { a.left, y, a.right, y + 28 }, L"Stamp MiniDV recording date on AVI", cfg.applyRecordingDateTimestamp,
        [this]() { controller_.Config().applyRecordingDateTimestamp = !controller_.Config().applyRecordingDateTimestamp; });

    D2D1_RECT_F ctaR{ a.left, a.bottom - 44.0f, a.right, a.bottom };
    if (stats.isRunning) {
        DrawButton("cl_stop", ctaR, L"⏹  Stop Capture & Finalize", [this]() {
            controller_.StopActiveWorkflow();
        }, false, true, false, true, 8.0f);
    } else {
        DrawButton("cl_start", ctaR, L"●  Start Classic DV Capture", [this]() {
            controller_.StartClassicCapture();
        }, true, false, false, controller_.IsDeviceConnected(), 8.0f);
    }
}

void MainWindow::DrawRecordToDvPanel(const D2D1_RECT_F& a, const CaptureStats& stats) {
    auto& cfg = controller_.Config();
    float y = a.top;

    d2d_.DrawTextStr(L"Record to DV Tape (DV-In)", { a.left, y, a.right, y + 24 }, d2d_.FontTitle(), ThemeColors::TextPrimary);
    y += 24;
    d2d_.DrawTextStr(L"Classic WinDV bidirectional mode — transmit Type-1/Type-2 AVI or .dv back to tape",
        { a.left, y, a.right, y + 18 }, d2d_.FontSmall(), ThemeColors::TextMuted);
    y += 30;

    D2D1_RECT_F fBox{ a.left, y, a.right - 92, y + 32 };
    d2d_.FillRounded(fBox, 6.0f, ThemeColors::BgCanvas);
    d2d_.StrokeRounded(fBox, 6.0f, ThemeColors::Border, 1.0f);
    std::wstring srcTxt = cfg.recordSourceFile.empty() ? L"No DV-AVI / .dv file selected..." : ShortenPath(cfg.recordSourceFile, 36);
    d2d_.DrawTextStr(srcTxt, { fBox.left + 8, fBox.top, fBox.right - 8, fBox.bottom }, d2d_.FontMonoSmall(), ThemeColors::TextSecondary);
    DrawButton("r2_browse", { fBox.right + 6, y, a.right, y + 32 }, L"Browse...", [this]() {
        BrowseForDvFile(controller_.Config().recordSourceFile, L"Select DV-AVI or Raw .dv File to Record to Tape");
    });
    y += 44;

    // Info card
    D2D1_RECT_F infoCard{ a.left, y, a.right, y + 150 };
    d2d_.FillRounded(infoCard, 8.0f, ThemeColors::BgCanvas);
    d2d_.StrokeRounded(infoCard, 8.0f, ThemeColors::Border, 1.0f);
    d2d_.DrawTextStr(L"BEFORE RECORDING TO TAPE", { infoCard.left + 12, infoCard.top + 10, infoCard.right - 12, infoCard.top + 28 },
        d2d_.FontMonoSmall(), ThemeColors::Accent);
    d2d_.DrawTextStr(L"1. Switch camcorder / deck to VTR / VCR mode.", { infoCard.left + 12, infoCard.top + 36, infoCard.right - 12, infoCard.top + 56 },
        d2d_.FontBody(), ThemeColors::TextSecondary);
    d2d_.DrawTextStr(L"2. Insert a writable (non-protected) MiniDV / Digital8 tape.", { infoCard.left + 12, infoCard.top + 60, infoCard.right - 12, infoCard.top + 80 },
        d2d_.FontBody(), ThemeColors::TextSecondary);
    d2d_.DrawTextStr(L"3. Ensure DV-In is enabled on your camcorder (EU models may require DV-In unlock).", { infoCard.left + 12, infoCard.top + 84, infoCard.right - 12, infoCard.top + 104 },
        d2d_.FontBody(), ThemeColors::TextSecondary);
    d2d_.DrawTextStr(L"4. Source AVI/DV must match tape standard (PAL 25fps or NTSC 29.97fps).", { infoCard.left + 12, infoCard.top + 108, infoCard.right - 12, infoCard.top + 128 },
        d2d_.FontBody(), ThemeColors::TextSecondary);
    y = infoCard.bottom + 18;

    // Progress indicator
    D2D1_RECT_F pCard{ a.left, y, a.right, y + 54 };
    d2d_.FillRounded(pCard, 8.0f, ThemeColors::BgCanvas);
    d2d_.StrokeRounded(pCard, 8.0f, ThemeColors::Border, 1.0f);
    std::wstring pMsg = stats.activeMode == CaptureMode::RecordToDv && !stats.stageMessage.empty()
        ? stats.stageMessage
        : L"Ready to stream DV frames to IEEE 1394 DV-In";
    d2d_.DrawTextStr(pMsg, { pCard.left + 10, pCard.top + 8, pCard.right - 10, pCard.top + 28 },
        d2d_.FontSmall(), ThemeColors::TextPrimary);
    D2D1_RECT_F barBg{ pCard.left + 10, pCard.top + 34, pCard.right - 10, pCard.top + 42 };
    d2d_.FillRounded(barBg, 4.0f, ThemeColors::BgControl);
    if (stats.activeMode == CaptureMode::RecordToDv && stats.progressRatio > 0.0) {
        d2d_.FillRounded({ barBg.left, barBg.top, barBg.left + (barBg.right - barBg.left) * static_cast<float>(stats.progressRatio), barBg.bottom },
            4.0f, ThemeColors::Crimson);
    }

    D2D1_RECT_F ctaR{ a.left, a.bottom - 44.0f, a.right, a.bottom };
    if (stats.isRunning) {
        DrawButton("r2_stop", ctaR, L"⏹  Stop Recording to Tape", [this]() {
            controller_.StopActiveWorkflow();
        }, false, true, false, true, 8.0f);
    } else {
        DrawButton("r2_start", ctaR, L"⏺  Record File to DV Tape", [this]() {
            controller_.StartRecordToDv(controller_.Config().recordSourceFile);
        }, true, false, false, controller_.IsDeviceConnected() && !cfg.recordSourceFile.empty(), 8.0f);
    }
}

void MainWindow::DrawAnalyzePanel(const D2D1_RECT_F& a, const CaptureStats& stats) {
    auto& cfg = controller_.Config();
    float y = a.top;

    d2d_.DrawTextStr(L"Analyze & Split Existing DV File", { a.left, y, a.right, y + 24 }, d2d_.FontTitle(), ThemeColors::TextPrimary);
    y += 24;
    d2d_.DrawTextStr(L"DVRescue-style STA error scan, date timestamp fix, & lossless scene splitting",
        { a.left, y, a.right, y + 18 }, d2d_.FontSmall(), ThemeColors::TextMuted);
    y += 28;

    D2D1_RECT_F fBox{ a.left, y, a.right - 92, y + 32 };
    d2d_.FillRounded(fBox, 6.0f, ThemeColors::BgCanvas);
    d2d_.StrokeRounded(fBox, 6.0f, ThemeColors::Border, 1.0f);
    std::wstring srcTxt = cfg.analyzeSourceFile.empty() ? L"Select any .avi or .dv file..." : ShortenPath(cfg.analyzeSourceFile, 36);
    d2d_.DrawTextStr(srcTxt, { fBox.left + 8, fBox.top, fBox.right - 8, fBox.bottom }, d2d_.FontMonoSmall(), ThemeColors::TextSecondary);
    DrawButton("an_browse", { fBox.right + 6, y, a.right, y + 32 }, L"Browse...", [this]() {
        BrowseForDvFile(controller_.Config().analyzeSourceFile, L"Select DV-AVI or Raw .dv File to Analyze / Split");
    });
    y += 40;

    // Health Report & Scene List Card
    auto rep = controller_.GetLatestReportSnapshot();
    D2D1_RECT_F repCard{ a.left, y, a.right, a.bottom - 134.0f };
    d2d_.FillRounded(repCard, 8.0f, ThemeColors::BgCanvas);
    d2d_.StrokeRounded(repCard, 8.0f, ThemeColors::Border, 1.0f);

    if (rep.totalFrames > 0) {
        wchar_t hdrBuf[96];
        swprintf_s(hdrBuf, L"TAPE HEALTH: %.1f%%   •   %llu FRAMES   •   %zu SCENES",
            rep.healthScore, rep.totalFrames, rep.scenes.size());
        D2D1_COLOR_F hCol = (rep.healthScore >= 99.0) ? ThemeColors::Emerald :
                            (rep.healthScore >= 90.0 ? ThemeColors::Amber : ThemeColors::Crimson);
        d2d_.DrawTextStr(hdrBuf, { repCard.left + 10, repCard.top + 8, repCard.right - 10, repCard.top + 26 },
            d2d_.FontMono(), hCol);

        std::wstring sub = Utf8ToW(VideoStandardName(rep.standard)) + L"  •  " + Utf8ToW(TapeFormatName(rep.format)) +
                           L"  •  STA=" + std::to_wstring(rep.totalConcealedBlocks) +
                           L"  •  AudErr=" + std::to_wstring(rep.totalAudioErrors);
        d2d_.DrawTextStr(sub, { repCard.left + 10, repCard.top + 26, repCard.right - 10, repCard.top + 44 },
            d2d_.FontMonoSmall(), ThemeColors::TextSecondary);

        float sy = repCard.top + 50.0f;
        for (size_t i = 0; i < rep.scenes.size() && sy + 20.0f < repCard.bottom - 6.0f; ++i) {
            const auto& sc = rep.scenes[i];
            D2D1_RECT_F row{ repCard.left + 8, sy, repCard.right - 8, sy + 20.0f };
            d2d_.FillRounded(row, 4.0f, ThemeColors::BgCard);
            wchar_t sBuf[160];
            swprintf_s(sBuf, L"#%02d  %S  (%llu fr)  %S  [%S]",
                sc.sceneIndex,
                sc.recDateTime.ToDisplayString().c_str(),
                sc.FrameCount(),
                sc.startTimecode.ToString().c_str(),
                sc.splitReason.c_str());
            d2d_.DrawTextStr(sBuf, { row.left + 6, row.top, row.right - 6, row.bottom },
                d2d_.FontMonoSmall(), sc.errorFrames > 0 ? ThemeColors::Amber : ThemeColors::TextPrimary);
            sy += 23.0f;
        }
    } else {
        d2d_.DrawTextStr(L"Run a capture or choose an existing .avi/.dv file to inspect scenes & errors.",
            repCard, d2d_.FontSmall(), ThemeColors::TextMuted, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }

    // Action buttons
    float btnY1 = a.bottom - 124.0f;
    float btnY2 = a.bottom - 82.0f;
    float btnY3 = a.bottom - 40.0f;
    bool canRun = !stats.isRunning && !cfg.analyzeSourceFile.empty();

    DrawButton("an_scan", { a.left, btnY1, a.right, btnY1 + 36 }, L"Analyze & Export DVRescue XML / JSON Report",
        [this]() { controller_.StartAnalyzeExistingFile(controller_.Config().analyzeSourceFile, false); },
        false, false, false, canRun, 7.0f);

    DrawButton("an_split", { a.left, btnY2, a.right, btnY2 + 36 }, L"Analyze & Losslessly Split into Scene Clips",
        [this]() { controller_.StartAnalyzeExistingFile(controller_.Config().analyzeSourceFile, true); },
        true, false, false, canRun, 7.0f);

    bool hasSplitScenes = false;
    for (const auto& s : rep.scenes) {
        if (!s.outputPath.empty() && GetFileAttributesW(s.outputPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
            hasSplitScenes = true;
            break;
        }
    }
    std::wstring gpBtnLbl = hasSplitScenes
        ? L"Upload Split Scenes to Google Photos"
        : L"Upload Scenes Folder to Google Photos...";
    DrawButton("an_gphotos", { a.left, btnY3, a.right, btnY3 + 38 }, gpBtnLbl,
        [this, hasSplitScenes]() {
            if (!controller_.IsGooglePhotosSignedIn() || controller_.Config().googleClientId.empty()) {
                showSettingsModal_ = true;
                showDeviceMenu_ = false;
                return;
            }
            if (hasSplitScenes) {
                controller_.StartUploadScenesToGooglePhotos(L"");
            } else {
                std::wstring folder = controller_.Config().outputFolder;
                if (BrowseForFolder(folder)) {
                    controller_.StartUploadScenesToGooglePhotos(folder);
                }
            }
        }, false, false, false, !stats.isRunning, 7.0f);
}

void MainWindow::DrawVhsLeftStage(const D2D1_RECT_F& area, const VhsStats& vhs) {
    const float gap = 12.0f;
    const float transportH = 62.0f;
    const float telemetryH = 148.0f;
    const float monitorH = std::max(260.0f, (area.bottom - area.top) - transportH - telemetryH - gap * 2.0f);

    D2D1_RECT_F monCard{ area.left, area.top, area.right, area.top + monitorH };
    D2D1_RECT_F barCard{ area.left, monCard.bottom + gap, area.right, monCard.bottom + gap + transportH };
    D2D1_RECT_F telCard{ area.left, barCard.bottom + gap, area.right, area.bottom };

    // 1. VHS Video Monitor
    d2d_.FillRounded(monCard, 10.0f, ThemeColors::BgCard);
    d2d_.StrokeRounded(monCard, 10.0f, ThemeColors::Border, 1.0f);

    const float innerPad = 10.0f;
    const float toolbarH = 34.0f;
    const float vuW = 68.0f;
    D2D1_RECT_F well{ monCard.left + innerPad, monCard.top + innerPad, monCard.right - innerPad - vuW - 8.0f, monCard.bottom - toolbarH - 8.0f };
    D2D1_RECT_F vuArea{ well.right + 8.0f, well.top, monCard.right - innerPad, well.bottom };

    d2d_.FillRounded(well, 8.0f, ThemeColors::VideoWell);
    d2d_.StrokeRounded(well, 8.0f, ThemeColors::Border, 1.0f);

    auto& cfg = controller_.Config();
    float targetAr = 4.0f / 3.0f;
    float wellW = well.right - well.left - 4.0f;
    float wellH = well.bottom - well.top - 4.0f;
    float drawW = wellW;
    float drawH = drawW / targetAr;
    if (drawH > wellH) { drawH = wellH; drawW = drawH * targetAr; }
    float vx = well.left + (well.right - well.left - drawW) * 0.5f;
    float vy = well.top + (well.bottom - well.top - drawH) * 0.5f;
    D2D1_RECT_F videoRect{ vx, vy, vx + drawW, vy + drawH };

    if (previewBitmap_ && vhs.isMonitoring) {
        d2d_.RT()->DrawBitmap(previewBitmap_, videoRect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        d2d_.RT()->DrawRectangle(videoRect, d2d_.Brush(D2D1::ColorF(1, 1, 1, 0.08f)), 1.0f);
    } else {
        d2d_.DrawTextStr(L"ANALOG VHS SIGNAL STANDBY",
            { well.left, well.top + wellH * 0.40f, well.right, well.top + wellH * 0.52f },
            d2d_.FontHeading(), ThemeColors::TextSecondary, DWRITE_TEXT_ALIGNMENT_CENTER);
        d2d_.DrawTextStr(L"Connect RGB/RCA-to-USB converter to your VCR and press PLAY on the VCR",
            { well.left + 20, well.top + wellH * 0.52f, well.right - 20, well.top + wellH * 0.64f },
            d2d_.FontBody(), ThemeColors::TextMuted, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // OSD overlay
    {
        bool pulse = ((animTick_ / 12) % 2) == 0;
        std::wstring badgeText = vhs.isRunning ? (pulse ? L"● REC VHS" : L"○ REC VHS")
            : (vhs.isMonitoring ? L"▶ VHS LIVE" : L"STANDBY");
        D2D1_COLOR_F badgeCol = vhs.isRunning ? ThemeColors::Crimson
            : (vhs.isMonitoring ? ThemeColors::Emerald : ThemeColors::TextSecondary);
        D2D1_RECT_F bR{ well.left + 12, well.top + 10, well.left + 128, well.top + 34 };
        d2d_.FillRounded(bR, 6.0f, ThemeColors::OsdBg);
        d2d_.DrawTextStr(badgeText, bR, d2d_.FontMono(), badgeCol, DWRITE_TEXT_ALIGNMENT_CENTER);

        wchar_t fmtBuf[96];
        swprintf_s(fmtBuf, L"%dx%d  •  %.2f fps  •  %ls", vhs.width, vhs.height, vhs.fps, vhs.pixelFormat.c_str());
        D2D1_RECT_F fR{ well.right - 310, well.top + 10, well.right - 12, well.top + 34 };
        d2d_.FillRounded(fR, 6.0f, ThemeColors::OsdBg);
        d2d_.DrawTextStr(fmtBuf, { fR.left + 8, fR.top, fR.right - 8, fR.bottom },
            d2d_.FontMonoSmall(), ThemeColors::Accent, DWRITE_TEXT_ALIGNMENT_TRAILING);

        if (vhs.blueScreenDetected && vhs.isMonitoring) {
            D2D1_RECT_F blR{ well.left + wellW * 0.5f - 115, well.top + 10, well.left + wellW * 0.5f + 115, well.top + 34 };
            d2d_.FillRounded(blR, 6.0f, ThemeColors::AmberSoft);
            d2d_.StrokeRounded(blR, 6.0f, ThemeColors::Amber, 1.0f);
            d2d_.DrawTextStr(L"VCR BLUE SCREEN / NO SIGNAL", blR, d2d_.FontMonoSmall(), ThemeColors::Amber, DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        D2D1_RECT_F tmR{ well.left + 12, well.bottom - 38, well.left + 160, well.bottom - 10 };
        d2d_.FillRounded(tmR, 6.0f, ThemeColors::OsdBg);
        d2d_.DrawTextStr(L"TIME " + FormatDuration(vhs.elapsedSeconds), { tmR.left + 10, tmR.top, tmR.right - 8, tmR.bottom },
            d2d_.FontMono(), ThemeColors::TextPrimary);
    }

    DvFrameMetadata dummyMeta{};
    dummyMeta.audio.channels = 2;
    DrawAudioMeters(vuArea, dummyMeta);

    // Monitor bottom quick toggles
    float ty = monCard.bottom - toolbarH - 2.0f;
    float tx = monCard.left + innerPad;
    DrawButton("vhs_mon_btn", { tx, ty, tx + 124, ty + 26 },
        vhs.isMonitoring ? L"USB Monitor: ON" : L"USB Monitor: OFF",
        [this]() {
            if (vhsController_.IsMonitoring()) vhsController_.StopMonitor();
            else vhsController_.StartMonitor();
        }, false, false, vhs.isMonitoring, !vhs.isRunning, 5.0f);
    tx += 130;

    DrawButton("vhs_deint_btn", { tx, ty, tx + 108, ty + 26 },
        cfg.vhsDeinterlace ? L"Deint: Blend" : L"Deint: Off",
        [this]() { controller_.Config().vhsDeinterlace = !controller_.Config().vhsDeinterlace; },
        false, false, cfg.vhsDeinterlace, true, 5.0f);
    tx += 114;

    DrawButton("vhs_mask_btn", { tx, ty, tx + 126, ty + 26 },
        cfg.vhsOverscanMask ? L"Overscan: ON" : L"Overscan: OFF",
        [this]() { controller_.Config().vhsOverscanMask = !controller_.Config().vhsOverscanMask; },
        false, false, cfg.vhsOverscanMask, true, 5.0f);
    tx += 132;

    DrawButton("vhs_range_btn", { tx, ty, tx + 134, ty + 26 },
        (cfg.vhsColorRange == 0) ? L"Range: Full 0-255" : L"Range: TV 16-235",
        [this]() {
            controller_.Config().vhsColorRange = (controller_.Config().vhsColorRange == 0) ? 1 : 0;
            vhsController_.ApplyLiveSettings();
        }, false, false, cfg.vhsColorRange == 0, true, 5.0f);
    tx += 140;

    std::wstring audSumm = vhsController_.ActiveAudioDevice().name;
    d2d_.DrawTextStr(audSumm, { tx, ty, monCard.right - innerPad, ty + 26 },
        d2d_.FontMonoSmall(), ThemeColors::TextMuted, DWRITE_TEXT_ALIGNMENT_TRAILING);

    // 2. Picture / Color & Speaker Bar (middle card)
    d2d_.FillRounded(barCard, 10.0f, ThemeColors::BgCard);
    d2d_.StrokeRounded(barCard, 10.0f, ThemeColors::Border, 1.0f);

    std::wstring procModeHdr = vhs.hwProcAmpAvailable
        ? L"PICTURE CONTROLS (USB HARDWARE)"
        : L"PICTURE CONTROLS (LIVE)";
    d2d_.DrawTextStr(procModeHdr,
        { barCard.left + 12, barCard.top + 5.0f, barCard.right - 308, barCard.top + 21.0f },
        d2d_.FontMonoSmall(), vhs.hwProcAmpAvailable ? ThemeColors::Emerald : ThemeColors::TextMuted);

    float ctrlLeft = barCard.left + 12.0f;
    float ctrlRight = barCard.right - 308.0f;
    float resetW = 52.0f;
    float cGap = 8.0f;
    float pillW = std::max(96.0f, (ctrlRight - ctrlLeft - resetW - cGap * 3.0f) / 3.0f);
    float py0 = barCard.top + 24.0f;
    float py1 = py0 + 28.0f;

    auto drawPicPill = [&](const char* id, float px, const wchar_t* lbl, int& valRef) {
        D2D1_RECT_F pr{ px, py0, px + pillW, py1 };
        d2d_.FillRounded(pr, 6.0f, ThemeColors::BgCanvas);
        d2d_.StrokeRounded(pr, 6.0f, ThemeColors::Border, 1.0f);

        float bw = 24.0f;
        DrawButton(std::string(id) + "_m", { pr.left + 2, pr.top + 2, pr.left + 2 + bw, pr.bottom - 2 }, L"-",
            [this, &valRef]() {
                valRef = std::max(-50, valRef - 5);
                vhsController_.ApplyLiveSettings();
            }, false, false, false, true, 4.0f);

        std::wstring vStr = std::wstring(lbl) + L" " + (valRef > 0 ? L"+" : L"") + std::to_wstring(valRef);
        d2d_.DrawTextStr(vStr, { pr.left + bw + 2, pr.top, pr.right - bw - 2, pr.bottom },
            d2d_.FontMonoSmall(), valRef != 0 ? ThemeColors::Accent : ThemeColors::TextPrimary,
            DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        DrawButton(std::string(id) + "_p", { pr.right - 2 - bw, pr.top + 2, pr.right - 2, pr.bottom - 2 }, L"+",
            [this, &valRef]() {
                valRef = std::min(50, valRef + 5);
                vhsController_.ApplyLiveSettings();
            }, false, false, false, true, 4.0f);
    };

    drawPicPill("vhs_br", ctrlLeft, L"Bright", controller_.Config().vhsBrightness);
    drawPicPill("vhs_ct", ctrlLeft + pillW + cGap, L"Contr", controller_.Config().vhsContrast);
    drawPicPill("vhs_st", ctrlLeft + (pillW + cGap) * 2.0f, L"Sat", controller_.Config().vhsSaturation);

    DrawButton("vhs_pic_rst", { ctrlRight - resetW, py0, ctrlRight, py1 }, L"Reset",
        [this]() { vhsController_.ResetPictureAdjustments(); },
        false, false, false, (cfg.vhsBrightness != 0 || cfg.vhsContrast != 0 || cfg.vhsSaturation != 0 || cfg.vhsHue != 0), 5.0f);

    float by = barCard.top + 13.0f;
    DrawButton("vhs_spk_bar", { barCard.right - 298, by + 2, barCard.right - 134, by + 34 },
        cfg.vhsMonitorAudio ? L"🔊 Speaker Monitor: ON" : L"🔇 Speaker Monitor: OFF",
        [this]() {
            controller_.Config().vhsMonitorAudio = !controller_.Config().vhsMonitorAudio;
            vhsController_.ApplyLiveSettings();
        }, false, false, cfg.vhsMonitorAudio, true, 6.0f);

    d2d_.DrawTextStr(FormatDuration(vhs.elapsedSeconds), { barCard.right - 126, by + 2, barCard.right - 14, by + 34 },
        d2d_.FontMonoLarge(), vhs.isRunning ? ThemeColors::Crimson : ThemeColors::Accent,
        DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    // 3. Bottom VHS Telemetry Card
    d2d_.FillRounded(telCard, 10.0f, ThemeColors::BgCard);
    d2d_.StrokeRounded(telCard, 10.0f, ThemeColors::Border, 1.0f);

    float pad = 12.0f;
    d2d_.DrawTextStr(L"VHS CAPTURE TELEMETRY & STATUS",
        { telCard.left + pad, telCard.top + 8, telCard.left + 320, telCard.top + 26 },
        d2d_.FontSmall(), ThemeColors::TextSecondary);

    std::wstring stMsg = vhs.lastError.empty() ? vhs.statusMessage : vhs.lastError;
    d2d_.DrawTextStr(stMsg, { telCard.left + pad, telCard.top + 30, telCard.right - pad, telCard.top + 54 },
        d2d_.FontMonoSmall(), vhs.lastError.empty() ? ThemeColors::TextPrimary : ThemeColors::Crimson);

    float tileY = telCard.top + 62.0f;
    float tileH = telCard.bottom - tileY - 10.0f;
    float totalW = (telCard.right - telCard.left) - pad * 2.0f;
    float tileGap = 8.0f;
    float tileW = (totalW - tileGap * 5.0f) / 6.0f;

    wchar_t resBuf[32], diskBuf[32], timerBuf[32];
    swprintf_s(resBuf, L"%dx%d", vhs.width, vhs.height);
    swprintf_s(diskBuf, L"%.1f GB", vhs.freeDiskSpaceGB);
    if (vhs.autoStopRemainingSec >= 0) {
        swprintf_s(timerBuf, L"%02d:%02d", vhs.autoStopRemainingSec / 60, vhs.autoStopRemainingSec % 60);
    } else if (cfg.vhsAutoStopMinutes > 0) {
        swprintf_s(timerBuf, L"%d min", cfg.vhsAutoStopMinutes);
    } else {
        wcscpy_s(timerBuf, L"Manual");
    }

    std::wstring sceneTxt = cfg.vhsAutoSplitScenes
        ? (std::to_wstring(std::max(1, vhs.scenesCreated)) + L" clip(s)")
        : L"Single";

    struct VhsKpi { std::wstring lbl; std::wstring val; D2D1_COLOR_F col; };
    VhsKpi kpis[6] = {
        { L"CAPTURED", std::to_wstring(vhs.capturedFrames) + L" fr", ThemeColors::TextPrimary },
        { L"DROPPED",  std::to_wstring(vhs.droppedFrames), vhs.droppedFrames == 0 ? ThemeColors::Emerald : ThemeColors::Crimson },
        { L"SCENES",   sceneTxt, ThemeColors::Accent },
        { L"FILE SIZE",FormatBytesHuman(vhs.bytesWritten), ThemeColors::TextPrimary },
        { L"AUTO-STOP",timerBuf, ThemeColors::TextPrimary },
        { L"FREE DISK",diskBuf, ThemeColors::TextPrimary }
    };

    for (int i = 0; i < 6; ++i) {
        D2D1_RECT_F tr{ telCard.left + pad + i * (tileW + tileGap), tileY, telCard.left + pad + i * (tileW + tileGap) + tileW, tileY + tileH };
        d2d_.FillRounded(tr, 6.0f, ThemeColors::BgCanvas);
        d2d_.StrokeRounded(tr, 6.0f, ThemeColors::Border, 1.0f);
        d2d_.DrawTextStr(kpis[i].lbl, { tr.left + 8, tr.top + 6, tr.right - 6, tr.top + 22 },
            d2d_.FontMonoSmall(), ThemeColors::TextMuted);
        d2d_.DrawTextStr(kpis[i].val, { tr.left + 8, tr.top + 26, tr.right - 6, tr.bottom - 6 },
            d2d_.FontMono(), kpis[i].col);
    }
}

void MainWindow::DrawVhsCapturePanel(const D2D1_RECT_F& a, const VhsStats& vhs) {
    auto& cfg = controller_.Config();
    float y = a.top;

    d2d_.DrawTextStr(L"VHS / Analog USB Capture", { a.left, y, a.right, y + 24 }, d2d_.FontTitle(), ThemeColors::TextPrimary);
    y += 22;
    d2d_.DrawTextStr(L"Transfer VHS tapes from your VCR via an RGB / RCA-to-USB converter",
        { a.left, y, a.right, y + 18 }, d2d_.FontSmall(), ThemeColors::TextMuted);
    y += 24;

    // USB Video & Audio source selectors
    float halfW = (a.right - a.left - 6.0f) * 0.5f;
    vhsVideoBtnRect_ = { a.left, y, a.left + halfW, y + 28 };
    vhsAudioBtnRect_ = { vhsVideoBtnRect_.right + 6, y, a.right, y + 28 };

    DrawButton("vhs_vid_sel", vhsVideoBtnRect_, L"Vid: " + vhsController_.ActiveVideoDevice().name, [this]() {
        showVhsVideoMenu_ = !showVhsVideoMenu_;
        showVhsAudioMenu_ = false;
        showDeviceMenu_ = false;
    }, false, false, showVhsVideoMenu_, !vhs.isRunning, 5.0f);

    DrawButton("vhs_aud_sel", vhsAudioBtnRect_, L"Aud: " + vhsController_.ActiveAudioDevice().name, [this]() {
        showVhsAudioMenu_ = !showVhsAudioMenu_;
        showVhsVideoMenu_ = false;
        showDeviceMenu_ = false;
    }, false, false, showVhsAudioMenu_, !vhs.isRunning, 5.0f);
    y += 34;

    // Destination Folder
    D2D1_RECT_F dirBox{ a.left, y, a.right - 134, y + 28 };
    d2d_.FillRounded(dirBox, 6.0f, ThemeColors::BgCanvas);
    d2d_.StrokeRounded(dirBox, 6.0f, ThemeColors::Border, 1.0f);
    d2d_.DrawTextStr(ShortenPath(cfg.outputFolder, 32), { dirBox.left + 8, dirBox.top, dirBox.right - 8, dirBox.bottom },
        d2d_.FontMonoSmall(), ThemeColors::TextSecondary);
    DrawButton("vhs_browse", { dirBox.right + 6, y, dirBox.right + 72, y + 28 }, L"Folder", [this]() {
        BrowseForFolder(controller_.Config().outputFolder);
    });
    DrawButton("vhs_open", { dirBox.right + 78, y, a.right, y + 28 }, L"Open", [this]() {
        OpenFolderInExplorer(controller_.Config().outputFolder);
    });
    y += 34;

    // Tape Name + Optional Manual Recording Date
    DrawButton("vhs_name", { a.left, y, a.left + halfW, y + 28 }, L"Tape: " + cfg.vhsTapeName, [this]() {
        PromptTextInput(L"VHS Tape Name", L"Enter tape name for output file:", controller_.Config().vhsTapeName);
    }, false, false, false, !vhs.isRunning, 5.0f);

    std::wstring dtLbl = cfg.vhsManualDate.empty() ? L"Date: None (Set...)" : (L"Date: " + cfg.vhsManualDate);
    DrawButton("vhs_date", { a.left + halfW + 6, y, a.right, y + 28 }, dtLbl, [this]() {
        std::wstring val = controller_.Config().vhsManualDate;
        if (PromptTextInput(L"Optional Tape Recording Date",
                L"Enter YYYY-MM-DD (or YYYY-MM-DD HH:MM:SS) — embedded in MP4/AVI for Google Photos timeline:", val, true)) {
            controller_.Config().vhsManualDate = val;
        }
    }, false, false, !cfg.vhsManualDate.empty(), !vhs.isRunning, 5.0f);
    y += 34;

    // Output Format (MP4 H.264/AAC vs Lossless YUY2 AVI)
    DrawButton("vhs_fmt_mp4", { a.left, y, a.left + halfW, y + 28 }, L"MP4 (H.264 / AAC)", [this]() {
        controller_.Config().vhsOutputFormat = 0;
    }, false, false, cfg.vhsOutputFormat == 0, !vhs.isRunning, 5.0f);
    DrawButton("vhs_fmt_avi", { a.left + halfW + 6, y, a.right, y + 28 }, L"Lossless YUY2 AVI", [this]() {
        controller_.Config().vhsOutputFormat = 1;
    }, false, false, cfg.vhsOutputFormat == 1, !vhs.isRunning, 5.0f);
    y += 34;

    // Video Standard (Auto / NTSC / PAL) + Input (Composite RCA / S-Video)
    float w3 = (a.right - a.left - 12.0f) / 3.0f;
    DrawButton("vhs_std_auto", { a.left, y, a.left + w3, y + 26 }, L"Auto Std", [this]() {
        controller_.Config().vhsVideoStandard = 0;
        vhsController_.RestartMonitorIfActive();
    }, false, false, cfg.vhsVideoStandard == 0, !vhs.isRunning, 5.0f);
    DrawButton("vhs_std_ntsc", { a.left + w3 + 6, y, a.left + 2 * w3 + 6, y + 26 }, L"NTSC (480)", [this]() {
        controller_.Config().vhsVideoStandard = 1;
        vhsController_.RestartMonitorIfActive();
    }, false, false, cfg.vhsVideoStandard == 1, !vhs.isRunning, 5.0f);
    DrawButton("vhs_std_pal", { a.left + 2 * w3 + 12, y, a.right, y + 26 }, L"PAL (576)", [this]() {
        controller_.Config().vhsVideoStandard = 2;
        vhsController_.RestartMonitorIfActive();
    }, false, false, cfg.vhsVideoStandard == 2, !vhs.isRunning, 5.0f);
    y += 32;

    DrawButton("vhs_in_rca", { a.left, y, a.left + halfW, y + 26 }, L"Input: Composite (RCA)", [this]() {
        controller_.Config().vhsInputType = 0;
        vhsController_.RestartMonitorIfActive();
    }, false, false, cfg.vhsInputType == 0, !vhs.isRunning, 5.0f);
    DrawButton("vhs_in_svid", { a.left + halfW + 6, y, a.right, y + 26 }, L"Input: S-Video", [this]() {
        controller_.Config().vhsInputType = 1;
        vhsController_.RestartMonitorIfActive();
    }, false, false, cfg.vhsInputType == 1, !vhs.isRunning, 5.0f);
    y += 32;

    // MP4 Quality Preset + Auto-Stop Timer steppers
    const wchar_t* qualNames[3] = { L"High 10M", L"Std 6M", L"3.5 Mbps" };
    DrawStepperRow("vhs_qual", { a.left, y, a.right, y + 28 }, L"MP4 H.264 Bitrate",
        qualNames[std::clamp(cfg.vhsQualityPreset, 0, 2)],
        [this]() { auto& q = controller_.Config().vhsQualityPreset; q = std::min(2, q + 1); },
        [this]() { auto& q = controller_.Config().vhsQualityPreset; q = std::max(0, q - 1); });
    y += 30;

    static constexpr int kTimers[6] = { 0, 30, 60, 120, 180, 240 };
    std::wstring timerTxt = (cfg.vhsAutoStopMinutes == 0) ? L"Manual" : (std::to_wstring(cfg.vhsAutoStopMinutes) + L" min");
    DrawStepperRow("vhs_timer", { a.left, y, a.right, y + 28 }, L"Auto-Stop Timer", timerTxt,
        [this]() {
            int cur = controller_.Config().vhsAutoStopMinutes;
            int prev = 0;
            for (int t : kTimers) { if (t < cur) prev = t; }
            controller_.Config().vhsAutoStopMinutes = prev;
        },
        [this]() {
            int cur = controller_.Config().vhsAutoStopMinutes;
            int next = 240;
            for (int t : kTimers) { if (t > cur) { next = t; break; } }
            controller_.Config().vhsAutoStopMinutes = next;
        });
    y += 32;

    // VHS Toggles
    const float rowH = 22.0f;
    DrawToggleRow("vhs_t_deint", { a.left, y, a.right, y + rowH }, L"Blend deinterlace (smooth VHS motion)", cfg.vhsDeinterlace,
        [this]() { controller_.Config().vhsDeinterlace = !controller_.Config().vhsDeinterlace; });
    y += rowH;
    DrawToggleRow("vhs_t_mask",  { a.left, y, a.right, y + rowH }, L"Mask VHS bottom head-switching static", cfg.vhsOverscanMask,
        [this]() { controller_.Config().vhsOverscanMask = !controller_.Config().vhsOverscanMask; });
    y += rowH;
    DrawToggleRow("vhs_t_aud",   { a.left, y, a.right, y + rowH }, L"Monitor VCR audio on PC speakers", cfg.vhsMonitorAudio,
        [this]() { controller_.Config().vhsMonitorAudio = !controller_.Config().vhsMonitorAudio; vhsController_.ApplyLiveSettings(); });
    y += rowH;
    DrawToggleRow("vhs_t_blue",  { a.left, y, a.right, y + rowH }, L"Auto-stop on VCR blue screen (15s)", cfg.vhsAutoStopBlueScreen,
        [this]() { controller_.Config().vhsAutoStopBlueScreen = !controller_.Config().vhsAutoStopBlueScreen; });
    y += rowH;
    DrawToggleRow("vhs_t_split", { a.left, y, a.right, y + rowH }, L"Auto-split clip on significant scene change", cfg.vhsAutoSplitScenes,
        [this]() { if (!vhsController_.IsRecording()) controller_.Config().vhsAutoSplitScenes = !controller_.Config().vhsAutoSplitScenes; });
    y += rowH + 2.0f;

    const wchar_t* sensLabels[3] = { L"Sensitivity: Low", L"Sensitivity: Med", L"Sensitivity: High" };
    int sensIdx = std::clamp(cfg.vhsSceneSensitivity, 0, 2);
    bool splitOptsEnabled = cfg.vhsAutoSplitScenes && !vhs.isRunning;
    DrawButton("vhs_split_sens", { a.left, y, a.left + halfW, y + 24 }, sensLabels[sensIdx],
        [this]() {
            auto& s = controller_.Config().vhsSceneSensitivity;
            s = (s + 1) % 3;
        }, false, false, cfg.vhsAutoSplitScenes, splitOptsEnabled, 5.0f);

    DrawButton("vhs_split_min", { a.left + halfW + 6, y, a.right, y + 24 },
        L"Min Clip: " + std::to_wstring(cfg.vhsSceneMinSeconds) + L"s",
        [this]() {
            static constexpr int kMinVals[5] = { 5, 10, 15, 30, 60 };
            int cur = controller_.Config().vhsSceneMinSeconds;
            int next = kMinVals[0];
            for (int v : kMinVals) { if (v > cur) { next = v; break; } }
            controller_.Config().vhsSceneMinSeconds = next;
        }, false, false, cfg.vhsAutoSplitScenes, splitOptsEnabled, 5.0f);
    y += 27.0f;

    DrawToggleRow("vhs_t_gp",    { a.left, y, a.right, y + rowH }, L"Upload finished clip(s) to Google Photos", cfg.vhsUploadToGooglePhotos,
        [this]() { controller_.Config().vhsUploadToGooglePhotos = !controller_.Config().vhsUploadToGooglePhotos; });

    // Big CTA Record / Stop button
    D2D1_RECT_F ctaR{ a.left, a.bottom - 42.0f, a.right, a.bottom };
    if (vhs.isRunning) {
        DrawButton("vhs_stop", ctaR, L"⏹  Stop & Finalize VHS Recording", [this]() {
            vhsController_.StopRecording();
        }, false, true, false, true, 8.0f);
    } else {
        DrawButton("vhs_start", ctaR, L"●  Start VHS Capture", [this]() {
            vhsController_.StartRecording();
        }, true, false, false, true, 8.0f);
    }
}

void MainWindow::DrawVhsVideoDropdownOverlay() {
    auto devs = vhsController_.VideoDevices();
    float menuW = std::max(340.0f, vhsVideoBtnRect_.right - vhsVideoBtnRect_.left);
    float itemH = 42.0f;
    float menuH = std::max(56.0f, devs.size() * itemH + 16.0f);
    D2D1_RECT_F mr{ std::max(10.0f, deviceBtnRect_.right - menuW), deviceBtnRect_.bottom + 6.0f,
                    std::max(350.0f, deviceBtnRect_.right), deviceBtnRect_.bottom + 6.0f + menuH };

    d2d_.FillRounded(mr, 8.0f, ThemeColors::BgHeader);
    d2d_.StrokeRounded(mr, 8.0f, ThemeColors::Accent, 1.2f);

    VhsVideoDevice cur = vhsController_.ActiveVideoDevice();
    float y = mr.top + 8.0f;
    for (size_t i = 0; i < devs.size(); ++i) {
        const auto& d = devs[i];
        D2D1_RECT_F ir{ mr.left + 8, y, mr.right - 8, y + itemH - 4 };
        std::string hid = "vhsvid_" + std::to_string(i);
        RegisterHit(hid, ir, [this, id = d.id]() {
            showVhsVideoMenu_ = false;
            vhsController_.SelectVideoDevice(id);
        }, true);

        bool sel = (d.id == cur.id);
        bool hov = (hoveredId_ == hid);
        if (sel) d2d_.FillRounded(ir, 6.0f, ThemeColors::AccentSoft);
        else if (hov) d2d_.FillRounded(ir, 6.0f, ThemeColors::BgControlHover);

        d2d_.DrawTextStr(d.name, { ir.left + 10, ir.top + 2, ir.right - 10, ir.top + 20 },
            d2d_.FontBody(), sel ? ThemeColors::Accent : ThemeColors::TextPrimary);
        d2d_.DrawTextStr(d.subtitle, { ir.left + 10, ir.top + 19, ir.right - 10, ir.bottom - 2 },
            d2d_.FontSmall(), ThemeColors::TextMuted);
        y += itemH;
    }
}

void MainWindow::DrawVhsAudioDropdownOverlay() {
    auto devs = vhsController_.AudioDevices();
    float menuW = 340.0f;
    float itemH = 34.0f;
    float menuH = std::max(50.0f, devs.size() * itemH + 16.0f);
    D2D1_RECT_F mr{ vhsAudioBtnRect_.right - menuW, vhsAudioBtnRect_.bottom + 6.0f,
                    vhsAudioBtnRect_.right, vhsAudioBtnRect_.bottom + 6.0f + menuH };

    d2d_.FillRounded(mr, 8.0f, ThemeColors::BgHeader);
    d2d_.StrokeRounded(mr, 8.0f, ThemeColors::Accent, 1.2f);

    VhsAudioDevice cur = vhsController_.ActiveAudioDevice();
    float y = mr.top + 8.0f;
    for (size_t i = 0; i < devs.size(); ++i) {
        const auto& d = devs[i];
        D2D1_RECT_F ir{ mr.left + 8, y, mr.right - 8, y + itemH - 4 };
        std::string hid = "vhsaud_" + std::to_string(i);
        RegisterHit(hid, ir, [this, wid = d.waveInId]() {
            showVhsAudioMenu_ = false;
            vhsController_.SelectAudioDevice(wid);
        }, true);

        bool sel = (d.waveInId == cur.waveInId);
        bool hov = (hoveredId_ == hid);
        if (sel) d2d_.FillRounded(ir, 6.0f, ThemeColors::AccentSoft);
        else if (hov) d2d_.FillRounded(ir, 6.0f, ThemeColors::BgControlHover);

        d2d_.DrawTextStr(d.name, { ir.left + 10, ir.top, ir.right - 10, ir.bottom },
            d2d_.FontBody(), sel ? ThemeColors::Accent : ThemeColors::TextPrimary);
        y += itemH;
    }
}

void MainWindow::DrawLogCard(const D2D1_RECT_F& area) {
    d2d_.FillRounded(area, 10.0f, ThemeColors::BgCard);
    d2d_.StrokeRounded(area, 10.0f, ThemeColors::Border, 1.0f);

    d2d_.DrawTextStr(L"ACTIVITY & DIAGNOSTIC LOG", { area.left + 12, area.top + 6, area.right - 12, area.top + 22 },
        d2d_.FontMonoSmall(), ThemeColors::TextMuted);

    auto logs = (activeTab_ == CaptureMode::VhsCapture)
        ? vhsController_.GetLogSnapshot(10)
        : controller_.GetLogSnapshot(10);
    float ly = area.top + 24.0f;
    float rowH = 17.0f;
    int maxVisible = std::max(1, static_cast<int>((area.bottom - ly - 6.0f) / rowH));
    size_t startIdx = (logs.size() > static_cast<size_t>(maxVisible)) ? (logs.size() - maxVisible) : 0;

    for (size_t i = startIdx; i < logs.size(); ++i) {
        const auto& e = logs[i];
        D2D1_COLOR_F c = ThemeColors::TextSecondary;
        if (e.level == LogEntry::Level::Success) c = ThemeColors::Emerald;
        else if (e.level == LogEntry::Level::Warn) c = ThemeColors::Amber;
        else if (e.level == LogEntry::Level::Error) c = ThemeColors::Crimson;

        d2d_.DrawTextStr(e.timestamp, { area.left + 12, ly, area.left + 72, ly + rowH }, d2d_.FontMonoSmall(), ThemeColors::TextMuted);
        d2d_.DrawTextStr(e.message, { area.left + 74, ly, area.right - 10, ly + rowH }, d2d_.FontSmall(), c);
        ly += rowH;
    }
}

void MainWindow::DrawDeviceDropdownOverlay() {
    float menuW = std::max(340.0f, deviceBtnRect_.right - deviceBtnRect_.left);
    float itemH = 44.0f;
    float menuH = std::max(60.0f, devices_.size() * itemH + 16.0f);
    D2D1_RECT_F mr{ deviceBtnRect_.right - menuW, deviceBtnRect_.bottom + 6.0f, deviceBtnRect_.right, deviceBtnRect_.bottom + 6.0f + menuH };

    d2d_.FillRounded(mr, 8.0f, ThemeColors::BgHeader);
    d2d_.StrokeRounded(mr, 8.0f, ThemeColors::Accent, 1.2f);

    DeviceInfo cur = controller_.ActiveDevice();
    float y = mr.top + 8.0f;
    for (size_t i = 0; i < devices_.size(); ++i) {
        const auto& d = devices_[i];
        D2D1_RECT_F ir{ mr.left + 8, y, mr.right - 8, y + itemH - 4 };
        std::string hid = "devitem_" + std::to_string(i);
        RegisterHit(hid, ir, [this, id = d.id]() {
            showDeviceMenu_ = false;
            controller_.SelectDevice(id);
        }, true);

        bool sel = (d.id == cur.id);
        bool hov = (hoveredId_ == hid);
        if (sel) d2d_.FillRounded(ir, 6.0f, ThemeColors::AccentSoft);
        else if (hov) d2d_.FillRounded(ir, 6.0f, ThemeColors::BgControlHover);

        d2d_.DrawTextStr(d.name, { ir.left + 10, ir.top + 3, ir.right - 10, ir.top + 21 },
            d2d_.FontBody(), sel ? ThemeColors::Accent : ThemeColors::TextPrimary);
        d2d_.DrawTextStr(d.friendlySubtitle, { ir.left + 10, ir.top + 20, ir.right - 10, ir.bottom - 2 },
            d2d_.FontSmall(), ThemeColors::TextMuted);
        y += itemH;
    }
}

void MainWindow::DrawSettingsModalOverlay(float W, float H) {
    // Scrim backdrop
    D2D1_RECT_F full{ 0, 0, W, H };
    d2d_.RT()->FillRectangle(full, d2d_.Brush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.55f)));
    RegisterHit("modal_scrim", full, [this]() { showSettingsModal_ = false; }, true);

    float mw = 560.0f, mh = 622.0f;
    D2D1_RECT_F card{ (W - mw) * 0.5f, (H - mh) * 0.5f, (W + mw) * 0.5f, (H + mh) * 0.5f };
    RegisterHit("modal_body", card, []() {}, true); // Swallow clicks inside modal

    d2d_.FillRounded(card, 12.0f, ThemeColors::BgCard);
    d2d_.StrokeRounded(card, 12.0f, ThemeColors::BorderLight, 1.2f);

    auto& cfg = controller_.Config();
    float x0 = card.left + 20.0f, x1 = card.right - 20.0f;
    float y = card.top + 16.0f;

    d2d_.DrawTextStr(L"Settings, Google Photos & Virtual Simulator", { x0, y, x1 - 74, y + 26 }, d2d_.FontTitle(), ThemeColors::TextPrimary);
    DrawButton("modal_close", { x1 - 68, y, x1, y + 28 }, L"Done", [this]() {
        controller_.ApplySimulatorSettings();
        controller_.Config().Save(CaptureConfig::DefaultConfigPath());
        showSettingsModal_ = false;
    }, true, false, false, true, 6.0f);
    y += 38;

    DrawToggleRow("set_subf", { x0, y, x1, y + 28 }, L"Create per-tape subfolder for 1-Click Preservation", cfg.createTapeSubfolder,
        [this]() { controller_.Config().createTapeSubfolder = !controller_.Config().createTapeSubfolder; });
    y += 30;

    DrawStepperRow("set_eot", { x0, y, x1, y + 32 }, L"Blank tail End-of-Tape timeout (sec)", std::to_wstring(cfg.endOfTapeBlankTimeoutSec) + L" s",
        [this]() { auto& t = controller_.Config().endOfTapeBlankTimeoutSec; t = std::max(3, t - 2); },
        [this]() { auto& t = controller_.Config().endOfTapeBlankTimeoutSec; t = std::min(60, t + 2); });
    y += 32;

    std::wstring mcpLbl = L"Embedded MCP Server (127.0.0.1:" + std::to_wstring(cfg.mcpServerPort) + L"/mcp)" +
        (mcpServer_ && mcpServer_->IsRunning() ? L"  ● Running" : L"  ○ Off");
    DrawToggleRow("set_mcp", { x0, y, x1, y + 28 }, mcpLbl, cfg.enableMcpServer,
        [this]() {
            auto& en = controller_.Config().enableMcpServer;
            en = !en;
            if (mcpServer_) {
                if (en) mcpServer_->Start(controller_.Config().mcpServerPort);
                else mcpServer_->Stop();
            }
        });
    y += 36;

    // Google Photos section
    d2d_.DrawTextStr(L"GOOGLE PHOTOS UPLOAD (LIBRARY API)", { x0, y, x1 - 150, y + 20 },
        d2d_.FontMonoSmall(), ThemeColors::Accent);
    bool signedIn = controller_.IsGooglePhotosSignedIn();
    bool authBusy = controller_.IsGooglePhotosAuthBusy();
    std::wstring gpBadge = authBusy ? L"● Authorizing..." : (signedIn ? L"● Connected" : L"○ Not signed in");
    D2D1_COLOR_F gpCol = authBusy ? ThemeColors::Amber : (signedIn ? ThemeColors::Emerald : ThemeColors::TextMuted);
    d2d_.DrawTextStr(gpBadge, { x1 - 150, y, x1, y + 20 }, d2d_.FontMonoSmall(), gpCol, DWRITE_TEXT_ALIGNMENT_TRAILING);
    y += 24;

    float gw = (x1 - x0 - 12.0f) / 3.0f;
    std::wstring impLbl = cfg.googleClientId.empty() ? L"Import client_secret.json" : L"Client JSON Loaded ✓";
    DrawButton("set_gp_imp", { x0, y, x0 + gw, y + 30 }, impLbl, [this]() {
        std::wstring p;
        if (BrowseForJsonFile(p, L"Select Google OAuth client_secret_*.json")) {
            controller_.ImportGoogleClientSecrets(p);
        }
    }, false, false, !cfg.googleClientId.empty(), !authBusy, 6.0f);

    if (signedIn) {
        DrawButton("set_gp_auth", { x0 + gw + 6, y, x0 + 2 * gw + 6, y + 30 }, L"Sign Out", [this]() {
            controller_.SignOutGooglePhotos();
        }, false, false, false, !authBusy, 6.0f);
    } else {
        DrawButton("set_gp_auth", { x0 + gw + 6, y, x0 + 2 * gw + 6, y + 30 },
            authBusy ? L"Check Browser..." : L"Sign in with Google", [this]() {
            controller_.StartGooglePhotosSignIn();
        }, true, false, false, !cfg.googleClientId.empty() && !authBusy, 6.0f);
    }

    DrawButton("set_gp_help", { x0 + 2 * gw + 12, y, x1, y + 30 }, L"Setup Guide", [this]() {
        ShowGooglePhotosSetupGuide();
    }, false, false, false, true, 6.0f);
    y += 36;

    DrawToggleRow("set_gp_alb", { x0, y, x1, y + 28 }, L"Add uploaded videos to a Google Photos album", cfg.googlePhotosCreateAlbum,
        [this]() { controller_.Config().googlePhotosCreateAlbum = !controller_.Config().googlePhotosCreateAlbum; });
    y += 30;

    std::wstring albLbl = cfg.googlePhotosAlbumName.empty()
        ? L"Album Name: Auto (uses Tape Name)   —   Click to set shared album"
        : (L"Album Name: \"" + cfg.googlePhotosAlbumName + L"\"   —   Click to change / clear");
    DrawButton("set_gp_albname", { x0, y, x1, y + 28 }, albLbl, [this]() {
        std::wstring cur = controller_.Config().googlePhotosAlbumName;
        if (PromptTextInput(L"Google Photos Album Name",
                L"Enter shared album name (leave blank for Auto per-tape album):", cur, true)) {
            controller_.Config().googlePhotosAlbumName = cur;
        }
    }, false, false, !cfg.googlePhotosAlbumName.empty(), cfg.googlePhotosCreateAlbum, 6.0f);
    y += 32;

    bool hasFfmpeg = !GooglePhotosClient::FindFfmpegExecutable(cfg.ffmpegPath).empty();
    std::wstring ffLbl = hasFfmpeg
        ? L"Deinterlace to MP4 via FFmpeg before upload (FFmpeg ready)"
        : L"Deinterlace to MP4 via FFmpeg (not in PATH — uploads AVI)";
    DrawToggleRow("set_gp_mp4", { x0, y, x1, y + 28 }, ffLbl, cfg.googlePhotosTranscodeMp4,
        [this]() { controller_.Config().googlePhotosTranscodeMp4 = !controller_.Config().googlePhotosTranscodeMp4; });
    y += 38;

    d2d_.DrawTextStr(L"VIRTUAL DV CAMCORDER SIMULATOR (FOR TESTING WITHOUT HARDWARE)",
        { x0, y, x1, y + 20 }, d2d_.FontMonoSmall(), ThemeColors::Accent);
    y += 24;

    DrawToggleRow("set_sim_pal", { x0, y, x1, y + 28 }, L"Virtual Tape Standard: PAL 625/50 (Off = NTSC 525/60)", cfg.simulatorPal,
        [this]() { controller_.Config().simulatorPal = !controller_.Config().simulatorPal; controller_.ApplySimulatorSettings(); });
    y += 30;

    DrawStepperRow("set_sim_dur", { x0, y, x1, y + 32 }, L"Virtual Tape Length (seconds)", std::to_wstring(cfg.simulatorDurationSec) + L" s",
        [this]() { auto& d = controller_.Config().simulatorDurationSec; d = std::max(9, d - 3); controller_.ApplySimulatorSettings(); },
        [this]() { auto& d = controller_.Config().simulatorDurationSec; d = std::min(120, d + 3); controller_.ApplySimulatorSettings(); });
    y += 38;

    // Virtual format pills
    struct SimFmt { TapeFormat f; const wchar_t* lbl; const char* id; };
    const SimFmt sfmts[3] = {
        { TapeFormat::DV_SP,    L"MiniDV (SP)",  "set_sf_dv" },
        { TapeFormat::DVCAM,    L"DVCAM",        "set_sf_dvcam" },
        { TapeFormat::DVCPRO50, L"DVCPRO50 4ch", "set_sf_dvc50" }
    };
    float sfw = (x1 - x0 - 12.0f) / 3.0f;
    for (int i = 0; i < 3; ++i) {
        DrawButton(sfmts[i].id, { x0 + i * (sfw + 6), y, x0 + i * (sfw + 6) + sfw, y + 30 }, sfmts[i].lbl,
            [this, f = sfmts[i].f]() {
                controller_.Config().simulatorFormat = f;
                controller_.ApplySimulatorSettings();
            }, false, false, cfg.simulatorFormat == sfmts[i].f, true, 6.0f);
    }
    y += 44;

    d2d_.DrawTextStr(L"Settings auto-save to %LOCALAPPDATA%\\MiniDVTransfer\\settings.ini",
        { x0, card.bottom - 34, x1, card.bottom - 12 }, d2d_.FontSmall(), ThemeColors::TextMuted);
}

} // namespace dv::ui
