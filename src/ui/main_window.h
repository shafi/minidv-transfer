#pragma once

#include "d2d_theme.h"
#include "core/capture_controller.h"
#include "core/vhs_capture.h"
#include "core/mcp_server.h"
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <windows.h>

namespace dv::ui {

class MainWindow {
public:
    MainWindow();
    ~MainWindow();

    bool Create(HINSTANCE hInst, int nCmdShow);
    int RunMessageLoop();

private:
    struct HitRegion {
        std::string id;
        D2D1_RECT_F rect{};
        std::function<void()> onClick;
        bool enabled = true;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    void OnPaint();
    void OnResize(UINT w, UINT h);
    void OnMouseMove(float x, float y);
    void OnLButtonDown(float x, float y);
    void OnLButtonUp(float x, float y);
    void OnTimer();

    // Native Windows dialogs
    bool BrowseForFolder(std::wstring& inOutFolder);
    bool BrowseForDvFile(std::wstring& inOutFile, const wchar_t* title);
    bool BrowseForJsonFile(std::wstring& inOutFile, const wchar_t* title);
    bool PromptTextInput(const std::wstring& title, const std::wstring& prompt, std::wstring& inOutValue, bool allowEmpty = false);
    void ShowGooglePhotosSetupGuide();

    // Drawing helpers (immediate-mode Fluent Dark UI with automatic hit-region registration)
    void RegisterHit(const std::string& id, const D2D1_RECT_F& r, std::function<void()> cb, bool enabled = true);
    void DrawButton(
        const std::string& id,
        const D2D1_RECT_F& r,
        const std::wstring& label,
        std::function<void()> onClick,
        bool primary = false,
        bool danger = false,
        bool active = false,
        bool enabled = true,
        float radius = 6.0f);
    void DrawToggleRow(
        const std::string& id,
        const D2D1_RECT_F& r,
        const std::wstring& label,
        bool value,
        std::function<void()> onToggle);
    void DrawStepperRow(
        const std::string& idPrefix,
        const D2D1_RECT_F& r,
        const std::wstring& label,
        const std::wstring& valueText,
        std::function<void()> onDec,
        std::function<void()> onInc);

    // Major UI Sections
    void DrawHeader(float W);
    void DrawLeftStage(const D2D1_RECT_F& area, const CaptureStats& stats, const DeckStatus& deck);
    void DrawVideoMonitor(const D2D1_RECT_F& card, const CaptureStats& stats, const DeckStatus& deck);
    void DrawAudioMeters(const D2D1_RECT_F& area, const DvFrameMetadata& meta);
    void DrawTransportBar(const D2D1_RECT_F& card, const CaptureStats& stats, const DeckStatus& deck);
    void DrawTimelineAndTelemetry(const D2D1_RECT_F& card, const CaptureStats& stats);

    void DrawRightPanel(const D2D1_RECT_F& area, const CaptureStats& stats);
    void DrawOneClickPanel(const D2D1_RECT_F& area, const CaptureStats& stats);
    void DrawClassicCapturePanel(const D2D1_RECT_F& area, const CaptureStats& stats);
    void DrawRecordToDvPanel(const D2D1_RECT_F& area, const CaptureStats& stats);
    void DrawAnalyzePanel(const D2D1_RECT_F& area, const CaptureStats& stats);
    void DrawVhsLeftStage(const D2D1_RECT_F& area, const VhsStats& vhs);
    void DrawVhsCapturePanel(const D2D1_RECT_F& area, const VhsStats& vhs);
    void DrawLogCard(const D2D1_RECT_F& area);

    void DrawDeviceDropdownOverlay();
    void DrawVhsVideoDropdownOverlay();
    void DrawVhsAudioDropdownOverlay();
    void DrawSettingsModalOverlay(float W, float H);

    void SyncPreviewBitmap();
    void RefreshDeviceList(bool autoConnectIfEmpty = false);
    void OpenFolderInExplorer(const std::wstring& folder);

    HWND hwnd_ = nullptr;
    HINSTANCE hInst_ = nullptr;
    D2DResources d2d_;
    ID2D1Bitmap* previewBitmap_ = nullptr;
    int previewBmpW_ = 0;
    int previewBmpH_ = 0;
    uint64_t previewVersion_ = 0;
    uint64_t vhsPreviewVersion_ = 0;

    CaptureController controller_;
    VhsCaptureController vhsController_;
    std::unique_ptr<McpServer> mcpServer_;
    std::vector<DeviceInfo> devices_;
    CaptureMode activeTab_ = CaptureMode::OneClickPreservation;

    float clientW_ = 1320.0f;
    float clientH_ = 820.0f;
    float mouseX_ = -1.0f;
    float mouseY_ = -1.0f;
    bool mouseDown_ = false;
    std::string hoveredId_;
    std::string pressedId_;
    std::vector<HitRegion> hits_;

    bool showDeviceMenu_ = false;
    D2D1_RECT_F deviceBtnRect_{};
    bool showVhsVideoMenu_ = false;
    D2D1_RECT_F vhsVideoBtnRect_{};
    bool showVhsAudioMenu_ = false;
    D2D1_RECT_F vhsAudioBtnRect_{};
    bool showSettingsModal_ = false;
    uint32_t animTick_ = 0;
    float smoothedVu_[4] = { -60.0f, -60.0f, -60.0f, -60.0f };
    float peakHoldVu_[4] = { -60.0f, -60.0f, -60.0f, -60.0f };
    DeckStatus lastDeckStatus_{};
};

} // namespace dv::ui
