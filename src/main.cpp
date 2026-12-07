#include "ui/main_window.h"
#include <objbase.h>
#include <windows.h>

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    int exitCode = 0;
    {
        dv::ui::MainWindow win;
        if (win.Create(hInstance, nCmdShow)) {
            exitCode = win.RunMessageLoop();
        } else {
            MessageBoxW(nullptr, L"Failed to initialize Direct2D / Win32 window.", L"MiniDV Transfer", MB_ICONERROR);
            exitCode = 1;
        }
    }

    CoUninitialize();
    return exitCode;
}
