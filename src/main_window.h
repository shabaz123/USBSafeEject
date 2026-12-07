#pragma once

#include "usb_discovery.h"
#include "eject_engine.h"
#include "blocker_diag.h"

#include <windows.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

class MainWindow {
public:
    MainWindow() = default;
    ~MainWindow();

    bool Create(HINSTANCE hInstance, int nCmdShow);
    HWND Handle() const { return m_hwnd; }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    void OnCreate();
    void OnSize(int width, int height);
    void OnCommand(WORD id, WORD notifyCode);
    void OnDestroy();
    void OnDeviceChange(WPARAM wParam);

    void UpdateFontAndDpi();
    void InitTooltips();
    void AddTooltip(HWND target, const wchar_t* text);
    void LayoutControls(int width, int height);
    void UpdateUiState();

    void StartRefreshDevices();
    void StartSafeEject();
    void StartScanBlockers();
    void StartCloseExplorerAndRetry();
    void StartForceDismountAndEject(const wchar_t* reasonLabel);
    void StartKillSelectedAppAndRetry();
    void StartTakeDiskOffline();
    void RelaunchAsAdmin();

    int GetSelectedDiskIndex() const;
    int GetSelectedBlockerIndex() const;
    void PopulateDevicesList(const std::vector<UsbDiskInfo>& disks);
    void PopulateBlockersList(const BlockerDiagReport& report);
    void AppendLog(const std::wstring& line);
    void SetStatusText(const std::wstring& text);
    void SetAdviceText(const std::wstring& text);

    void PostProgress(int pct, const std::wstring& statusLine, const std::wstring& logLine);
    void JoinWorkerIfDone();

    HINSTANCE m_hInst = nullptr;
    HWND m_hwnd = nullptr;
    HFONT m_font = nullptr;
    HFONT m_boldFont = nullptr;
    HFONT m_monoFont = nullptr;
    UINT m_dpi = 96;

    // Child controls
    HWND m_lblDrivesHdr = nullptr;
    HWND m_listDevices = nullptr;
    HWND m_btnRefresh = nullptr;
    HWND m_btnEject = nullptr;
    HWND m_btnScan = nullptr;
    HWND m_btnCancel = nullptr;
    HWND m_btnAdmin = nullptr;
    HWND m_progress = nullptr;
    HWND m_lblStatus = nullptr;
    HWND m_lblAdvice = nullptr;
    HWND m_listBlockers = nullptr;
    HWND m_grpReasons = nullptr;
    HWND m_btnReasonExplorer = nullptr;
    HWND m_btnReasonService = nullptr;
    HWND m_btnReasonKillApp = nullptr;
    HWND m_btnReasonDismount = nullptr;
    HWND m_btnReasonOffline = nullptr;
    HWND m_editLog = nullptr;
    HWND m_tooltip = nullptr;

    std::vector<UsbDiskInfo> m_disks;
    std::vector<BlockerInfo> m_blockers;

    std::atomic_bool m_busy{false};
    std::atomic_bool m_cancelFlag{false};
    std::thread m_worker;
};
