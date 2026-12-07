#include "main_window.h"
#include "resource.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <dbt.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace {

constexpr wchar_t kWndClass[] = L"UsbSafeEjectMainWindow";
constexpr int kDefaultTimeoutMs = 12000;
constexpr int kDiagTimeoutMs = 5000;

struct ProgressPayload {
    int percent = 0;
    std::wstring statusLine;
    std::wstring logLine;
};

struct EjectDonePayload {
    EjectResult result;
    BlockerDiagReport diag;
    bool ranDiag = false;
    DWORD diskNumber = 0;
};

std::wstring CurrentTimestamp() {
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t buf[32] = {};
    swprintf_s(buf, L"%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);
    return buf;
}

int ScaleDpi(int px, UINT dpi) {
    return MulDiv(px, static_cast<int>(dpi), 96);
}

void EnableListViewDoubleBuffer(HWND hList) {
    ListView_SetExtendedListViewStyle(
        hList,
        LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER);
}

} // namespace

MainWindow::~MainWindow() {
    m_cancelFlag.store(true);
    if (m_worker.joinable()) {
        m_worker.join();
    }
    if (m_font) DeleteObject(m_font);
    if (m_boldFont) DeleteObject(m_boldFont);
    if (m_monoFont) DeleteObject(m_monoFont);
}

bool MainWindow::Create(HINSTANCE hInstance, int nCmdShow) {
    m_hInst = hInstance;

    HICON hIconBig = static_cast<HICON>(LoadImageW(
        hInstance, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    HICON hIconSmall = static_cast<HICON>(LoadImageW(
        hInstance, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = MainWindow::WndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kWndClass;
    wc.hIcon = hIconBig ? hIconBig : LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = hIconSmall ? hIconSmall : LoadIconW(nullptr, IDI_APPLICATION);

    if (!RegisterClassExW(&wc)) {
        return false;
    }

    std::wstring title = L"USB Safe Eject Utility (Windows 11)";
    if (IsProcessElevated()) {
        title += L" [Administrator]";
    }

    UINT sysDpi = GetDpiForSystem();
    RECT workArea = {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    int maxW = (workArea.right - workArea.left) * 92 / 100;
    int maxH = (workArea.bottom - workArea.top) * 92 / 100;
    int initW = std::min<int>(ScaleDpi(960, sysDpi), maxW);
    int initH = std::min<int>(ScaleDpi(800, sysDpi), maxH);
    int initX = workArea.left + ((workArea.right - workArea.left) - initW) / 2;
    int initY = workArea.top + ((workArea.bottom - workArea.top) - initH) / 2;

    m_hwnd = CreateWindowExW(
        0,
        kWndClass,
        title.c_str(),
        WS_OVERLAPPEDWINDOW,
        initX, initY, initW, initH,
        nullptr, nullptr, hInstance, this);

    if (!m_hwnd) {
        return false;
    }

    ShowWindow(m_hwnd, nCmdShow);
    UpdateWindow(m_hwnd);
    return true;
}

LRESULT CALLBACK MainWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    MainWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<MainWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->m_hwnd = hwnd;
    } else {
        self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) {
        return self->HandleMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT MainWindow::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE:
        OnCreate();
        return 0;

    case WM_SIZE:
        OnSize(LOWORD(lParam), HIWORD(lParam));
        return 0;

    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMinTrackSize.x = ScaleDpi(820, m_dpi);
        mmi->ptMinTrackSize.y = ScaleDpi(680, m_dpi);
        return 0;
    }

    case WM_DPICHANGED: {
        m_dpi = HIWORD(wParam);
        UpdateFontAndDpi();
        const auto* rc = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(m_hwnd, nullptr, rc->left, rc->top,
                     rc->right - rc->left, rc->bottom - rc->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }

    case WM_COMMAND:
        OnCommand(LOWORD(wParam), HIWORD(wParam));
        return 0;

    case WM_NOTIFY: {
        const auto* hdr = reinterpret_cast<const NMHDR*>(lParam);
        if (hdr && (hdr->idFrom == IDC_LIST_DEVICES || hdr->idFrom == IDC_LIST_BLOCKERS) &&
            hdr->code == LVN_ITEMCHANGED) {
            UpdateUiState();
        }
        return 0;
    }

    case WM_DEVICECHANGE:
        OnDeviceChange(wParam);
        return TRUE;

    case WM_APP_DEVICES_LOADED: {
        auto* disks = reinterpret_cast<std::vector<UsbDiskInfo>*>(lParam);
        JoinWorkerIfDone();
        m_busy.store(false);
        if (disks) {
            PopulateDevicesList(*disks);
            delete disks;
        }
        UpdateUiState();
        return 0;
    }

    case WM_APP_EJECT_PROGRESS: {
        auto* payload = reinterpret_cast<ProgressPayload*>(lParam);
        if (payload) {
            SendMessageW(m_progress, PBM_SETPOS, static_cast<WPARAM>(payload->percent), 0);
            if (!payload->statusLine.empty()) {
                SetStatusText(payload->statusLine);
            }
            if (!payload->logLine.empty()) {
                AppendLog(payload->logLine);
            }
            delete payload;
        }
        return 0;
    }

    case WM_APP_EJECT_DONE: {
        auto* done = reinterpret_cast<EjectDonePayload*>(lParam);
        JoinWorkerIfDone();
        m_busy.store(false);
        if (done) {
            SendMessageW(m_progress, PBM_SETPOS, 100, 0);
            SetStatusText(done->result.summary);
            if (!done->result.detail.empty()) {
                AppendLog(done->result.detail);
            }
            if (done->ranDiag) {
                PopulateBlockersList(done->diag);
                SetAdviceText(done->diag.adviceSummary);
            } else if (done->result.outcome == EjectOutcome::Success) {
                m_blockers.clear();
                ListView_DeleteAllItems(m_listBlockers);
                SetAdviceText(L"Success: " + done->result.summary + L" You can now unplug the USB cable.");
            } else {
                SetAdviceText(done->result.summary + (done->result.detail.empty() ? L"" : (L" " + done->result.detail)));
            }

            bool refreshAfter = (done->result.outcome == EjectOutcome::Success);
            delete done;
            UpdateUiState();
            if (refreshAfter) {
                StartRefreshDevices();
            }
        } else {
            UpdateUiState();
        }
        return 0;
    }

    case WM_APP_DIAG_DONE: {
        auto* report = reinterpret_cast<BlockerDiagReport*>(lParam);
        JoinWorkerIfDone();
        m_busy.store(false);
        SendMessageW(m_progress, PBM_SETPOS, 100, 0);
        if (report) {
            PopulateBlockersList(*report);
            SetAdviceText(report->adviceSummary);
            SetStatusText(L"Blocker scan complete: " + std::to_wstring(report->blockers.size()) + L" open handle(s) found.");
            AppendLog(L"[Scan] Found " + std::to_wstring(report->blockers.size()) + L" open handle(s)." +
                      (report->hasPagefile ? L" [Pagefile detected!]" : L""));
            delete report;
        }
        UpdateUiState();
        return 0;
    }

    case WM_CLOSE:
        m_cancelFlag.store(true);
        DestroyWindow(m_hwnd);
        return 0;

    case WM_DESTROY:
        OnDestroy();
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(m_hwnd, msg, wParam, lParam);
}

void MainWindow::OnCreate() {
    m_dpi = GetDpiForWindow(m_hwnd);

    auto makeBtn = [&](int id, const wchar_t* text, DWORD extraStyle = 0) {
        return CreateWindowExW(
            0, L"BUTTON", text,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON | extraStyle,
            0, 0, 100, 30, m_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), m_hInst, nullptr);
    };

    m_lblDrivesHdr = CreateWindowExW(
        0, L"STATIC", L"1. Select a USB drive to safely eject:",
        WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE | SS_NOPREFIX,
        0, 0, 260, 28, m_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LBL_DRIVES_HDR)), m_hInst, nullptr);

    m_btnRefresh = makeBtn(IDC_BTN_REFRESH, L"Refresh Drives");
    m_btnAdmin = makeBtn(IDC_BTN_ADMIN, IsProcessElevated() ? L"Running as Admin" : L"Run as Administrator");
    if (IsProcessElevated()) {
        EnableWindow(m_btnAdmin, FALSE);
    }

    m_listDevices = CreateWindowExW(
        WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
        0, 0, 100, 100, m_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LIST_DEVICES)), m_hInst, nullptr);
    EnableListViewDoubleBuffer(m_listDevices);

    auto addCol = [](HWND lv, int idx, const wchar_t* name, int width) {
        LVCOLUMNW col = {};
        col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        col.pszText = const_cast<wchar_t*>(name);
        col.cx = width;
        col.iSubItem = idx;
        ListView_InsertColumn(lv, idx, &col);
    };

    addCol(m_listDevices, 0, L"Disk", ScaleDpi(55, m_dpi));
    addCol(m_listDevices, 1, L"Device Name", ScaleDpi(210, m_dpi));
    addCol(m_listDevices, 2, L"Drive Letters / Labels", ScaleDpi(250, m_dpi));
    addCol(m_listDevices, 3, L"Type", ScaleDpi(155, m_dpi));
    addCol(m_listDevices, 4, L"Size", ScaleDpi(85, m_dpi));
    addCol(m_listDevices, 5, L"Status", ScaleDpi(85, m_dpi));

    m_btnEject = makeBtn(IDC_BTN_EJECT, L"2. Safe Eject Selected", BS_DEFPUSHBUTTON);
    m_btnScan = makeBtn(IDC_BTN_SCAN_BLOCKERS, L"Scan What's Using Drive");
    m_btnCancel = makeBtn(IDC_BTN_CANCEL, L"Cancel");

    m_progress = CreateWindowExW(
        0, PROGRESS_CLASSW, L"",
        WS_CHILD | WS_VISIBLE | PBS_SMOOTH,
        0, 0, 100, 20, m_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PROGRESS_BAR)), m_hInst, nullptr);
    SendMessageW(m_progress, PBM_SETRANGE, 0, MAKELPARAM(0, 100));

    m_lblStatus = CreateWindowExW(
        0, L"STATIC", L"Ready. Select a USB drive above to safely eject.",
        WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE | SS_NOPREFIX,
        0, 0, 100, 24, m_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LBL_STATUS)), m_hInst, nullptr);

    m_lblAdvice = CreateWindowExW(
        WS_EX_STATICEDGE, L"STATIC",
        L"If Windows won't eject the drive, this utility will flush buffers, detect open handles, and offer safe recovery options.",
        WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
        0, 0, 100, 38, m_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LBL_ADVICE)), m_hInst, nullptr);

    m_listBlockers = CreateWindowExW(
        WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
        0, 0, 100, 100, m_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LIST_BLOCKERS)), m_hInst, nullptr);
    EnableListViewDoubleBuffer(m_listBlockers);

    addCol(m_listBlockers, 0, L"Process", ScaleDpi(165, m_dpi));
    addCol(m_listBlockers, 1, L"PID", ScaleDpi(75, m_dpi));
    addCol(m_listBlockers, 2, L"Category", ScaleDpi(135, m_dpi));
    addCol(m_listBlockers, 3, L"Open Path on Drive", ScaleDpi(480, m_dpi));

    m_grpReasons = CreateWindowExW(
        0, L"BUTTON", L"Can't Close the Program? Choose Your Reason / Next Step:",
        WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
        0, 0, 100, 80, m_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_GRP_REASONS)), m_hInst, nullptr);

    m_btnReasonExplorer = makeBtn(IDC_BTN_REASON_EXPLORER, L"It's File Explorer (Close Drive Windows)");
    m_btnReasonService = makeBtn(IDC_BTN_REASON_SERVICE, L"Windows Service (Flush && Dismount)");
    m_btnReasonKillApp = makeBtn(IDC_BTN_REASON_KILL_APP, L"App Won't Close (End Selected App)");
    m_btnReasonDismount = makeBtn(IDC_BTN_REASON_DISMOUNT, L"Still Blocked (Force Dismount && Eject)");
    m_btnReasonOffline = makeBtn(IDC_BTN_REASON_OFFLINE, L"Driver Veto (Take Disk Offline)");

    m_editLog = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY,
        0, 0, 100, 100, m_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_EDIT_LOG)), m_hInst, nullptr);

    UpdateFontAndDpi();
    InitTooltips();

    RECT rc = {};
    GetClientRect(m_hwnd, &rc);
    LayoutControls(rc.right - rc.left, rc.bottom - rc.top);

    AppendLog(L"Started USB Safe Eject Utility. Scanning for USB storage devices...");
    StartRefreshDevices();
}

void MainWindow::UpdateFontAndDpi() {
    if (m_font) DeleteObject(m_font);
    if (m_boldFont) DeleteObject(m_boldFont);
    if (m_monoFont) DeleteObject(m_monoFont);

    int h = -ScaleDpi(12, m_dpi);
    m_font = CreateFontW(h, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                         OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                         DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    m_boldFont = CreateFontW(h, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                             DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    m_monoFont = CreateFontW(-ScaleDpi(11, m_dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                             FIXED_PITCH | FF_MODERN, L"Consolas");

    HWND stdCtrls[] = {
        m_listDevices, m_btnRefresh, m_btnEject, m_btnScan, m_btnCancel, m_btnAdmin,
        m_lblStatus, m_listBlockers, m_grpReasons, m_btnReasonExplorer,
        m_btnReasonService, m_btnReasonKillApp, m_btnReasonDismount, m_btnReasonOffline
    };
    for (HWND c : stdCtrls) {
        if (c) SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);
    }
    if (m_lblDrivesHdr) SendMessageW(m_lblDrivesHdr, WM_SETFONT, reinterpret_cast<WPARAM>(m_boldFont), TRUE);
    if (m_lblAdvice) SendMessageW(m_lblAdvice, WM_SETFONT, reinterpret_cast<WPARAM>(m_boldFont), TRUE);
    if (m_editLog) SendMessageW(m_editLog, WM_SETFONT, reinterpret_cast<WPARAM>(m_monoFont), TRUE);
    if (m_tooltip) {
        SendMessageW(m_tooltip, TTM_SETMAXTIPWIDTH, 0, ScaleDpi(360, m_dpi));
    }
}

void MainWindow::InitTooltips() {
    m_tooltip = CreateWindowExW(
        WS_EX_TOPMOST,
        TOOLTIPS_CLASSW,
        nullptr,
        WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
        m_hwnd, nullptr, m_hInst, nullptr);

    if (!m_tooltip) return;
    SendMessageW(m_tooltip, TTM_SETMAXTIPWIDTH, 0, ScaleDpi(360, m_dpi));
    SendMessageW(m_tooltip, TTM_SETDELAYTIME, TTDT_INITIAL, 350);
    SendMessageW(m_tooltip, TTM_SETDELAYTIME, TTDT_AUTOPOP, 14000);

    AddTooltip(m_btnRefresh,
               L"Re-scans attached USB storage devices and mounted drive letters. "
               L"The list also updates automatically when USB drives are plugged in or removed.");
    AddTooltip(m_btnAdmin,
               L"Optional for standard safe eject. Needed if a Windows service or elevated app is locking the drive, "
               L"to force-dismount volumes, or to take a disk offline.");
    AddTooltip(m_btnEject,
               L"Runs the multi-stage safe eject pipeline: tries Windows PnP eject first, then flushes write caches, "
               L"locks, and dismounts volumes before retrying (12s finite timeout).");
    AddTooltip(m_btnScan,
               L"Scans open disk handles to show which programs, File Explorer windows, or Windows services "
               L"are currently using the selected drive.");
    AddTooltip(m_btnCancel,
               L"Aborts the active eject or handle-scan operation immediately without hanging.");
    AddTooltip(m_btnReasonExplorer,
               L"Cleanly closes only File Explorer windows/tabs viewing this drive (leaving other windows open), "
               L"then retries safe eject.");
    AddTooltip(m_btnReasonService,
               L"Use when Search Indexer, Windows Defender, or another background service holds the drive: "
               L"flushes all write buffers, dismounts volumes, and retries eject.");
    AddTooltip(m_btnReasonKillApp,
               L"Terminates the user application selected in the blockers table above (unsaved data in that app "
               L"will be lost), then retries safe eject.");
    AddTooltip(m_btnReasonDismount,
               L"Flushes all pending writes and force-dismounts every partition (invalidating open handles safely), "
               L"then retries Windows PnP eject.");
    AddTooltip(m_btnReasonOffline,
               L"Safe last resort when a driver vetoes PnP eject: flushes and dismounts all volumes, then sets the "
               L"disk Offline so Windows cannot write to it (requires Administrator).");
}

void MainWindow::AddTooltip(HWND target, const wchar_t* text) {
    if (!m_tooltip || !target || !text) return;
    TOOLINFOW ti = {};
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    ti.hwnd = m_hwnd;
    ti.uId = reinterpret_cast<UINT_PTR>(target);
    ti.lpszText = const_cast<wchar_t*>(text);
    SendMessageW(m_tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
}

void MainWindow::OnSize(int width, int height) {
    LayoutControls(width, height);
}

void MainWindow::LayoutControls(int width, int height) {
    const int pad = ScaleDpi(12, m_dpi);
    const int gap = ScaleDpi(8, m_dpi);
    const int btnH = ScaleDpi(30, m_dpi);
    const int innerW = std::max<int>(200, width - 2 * pad);

    int y = pad;

    // Row 1 (Top-Down Step 1): Header label + Refresh on left, Run as Admin on right
    int wRefresh = ScaleDpi(120, m_dpi);
    int wAdmin = ScaleDpi(165, m_dpi);
    int wHdr = std::max<int>(180, innerW - wRefresh - wAdmin - gap * 2);
    MoveWindow(m_lblDrivesHdr, pad, y + ScaleDpi(2, m_dpi), wHdr, btnH - ScaleDpi(4, m_dpi), TRUE);
    MoveWindow(m_btnRefresh, pad + wHdr + gap, y, wRefresh, btnH, TRUE);
    MoveWindow(m_btnAdmin, width - pad - wAdmin, y, wAdmin, btnH, TRUE);
    y += btnH + gap;

    // Row 2: Devices list
    int devListH = ScaleDpi(145, m_dpi);
    MoveWindow(m_listDevices, pad, y, innerW, devListH, TRUE);
    {
        int c0 = ListView_GetColumnWidth(m_listDevices, 0);
        int c1 = ListView_GetColumnWidth(m_listDevices, 1);
        int c2 = ListView_GetColumnWidth(m_listDevices, 2);
        int c3 = ListView_GetColumnWidth(m_listDevices, 3);
        int c4 = ListView_GetColumnWidth(m_listDevices, 4);
        int rem = std::max<int>(ScaleDpi(75, m_dpi), innerW - (c0 + c1 + c2 + c3 + c4) - ScaleDpi(24, m_dpi));
        ListView_SetColumnWidth(m_listDevices, 5, rem);
    }
    y += devListH + gap;

    // Row 3 (Top-Down Step 2): Actions for selected drive (left-to-right) + Progress/Status
    int x = pad;
    int wEject = ScaleDpi(165, m_dpi);
    int wScan = ScaleDpi(175, m_dpi);
    int wCancel = ScaleDpi(85, m_dpi);
    MoveWindow(m_btnEject, x, y, wEject, btnH, TRUE); x += wEject + gap;
    MoveWindow(m_btnScan, x, y, wScan, btnH, TRUE); x += wScan + gap;
    MoveWindow(m_btnCancel, x, y, wCancel, btnH, TRUE); x += wCancel + gap;

    int progW = ScaleDpi(170, m_dpi);
    int progH = ScaleDpi(20, m_dpi);
    int progY = y + (btnH - progH) / 2;
    MoveWindow(m_progress, x, progY, progW, progH, TRUE);
    int statusX = x + progW + gap;
    int statusW = std::max<int>(100, width - pad - statusX);
    MoveWindow(m_lblStatus, statusX, y + ScaleDpi(2, m_dpi), statusW, btnH - ScaleDpi(4, m_dpi), TRUE);
    y += btnH + gap;

    // Row 4: Advice banner
    int adviceH = ScaleDpi(38, m_dpi);
    MoveWindow(m_lblAdvice, pad, y, innerW, adviceH, TRUE);
    y += adviceH + gap;

    // Row 5: Blockers list
    int blockH = ScaleDpi(125, m_dpi);
    MoveWindow(m_listBlockers, pad, y, innerW, blockH, TRUE);
    {
        int b0 = ListView_GetColumnWidth(m_listBlockers, 0);
        int b1 = ListView_GetColumnWidth(m_listBlockers, 1);
        int b2 = ListView_GetColumnWidth(m_listBlockers, 2);
        int rem = std::max<int>(ScaleDpi(200, m_dpi), innerW - (b0 + b1 + b2) - ScaleDpi(24, m_dpi));
        ListView_SetColumnWidth(m_listBlockers, 3, rem);
    }
    y += blockH + gap;

    // Row 6: Reason / Action GroupBox (2 rows of buttons inside)
    int grpPad = ScaleDpi(10, m_dpi);
    int grpTopOffset = ScaleDpi(22, m_dpi);
    int grpH = grpTopOffset + btnH * 2 + gap + grpPad;
    MoveWindow(m_grpReasons, pad, y, innerW, grpH, TRUE);

    int row1Y = y + grpTopOffset;
    int row2Y = row1Y + btnH + gap;
    int btn3W = (innerW - 2 * grpPad - 2 * gap) / 3;
    int btn2W = (innerW - 2 * grpPad - gap) / 2;

    MoveWindow(m_btnReasonExplorer, pad + grpPad, row1Y, btn3W, btnH, TRUE);
    MoveWindow(m_btnReasonService, pad + grpPad + btn3W + gap, row1Y, btn3W, btnH, TRUE);
    MoveWindow(m_btnReasonKillApp, pad + grpPad + (btn3W + gap) * 2, row1Y, btn3W, btnH, TRUE);

    MoveWindow(m_btnReasonDismount, pad + grpPad, row2Y, btn2W, btnH, TRUE);
    MoveWindow(m_btnReasonOffline, pad + grpPad + btn2W + gap, row2Y, btn2W, btnH, TRUE);
    y += grpH + gap;

    // Row 7: Log box takes remaining height
    int logH = std::max<int>(ScaleDpi(90, m_dpi), height - y - pad);
    MoveWindow(m_editLog, pad, y, innerW, logH, TRUE);
}

void MainWindow::OnCommand(WORD id, WORD /*notifyCode*/) {
    switch (id) {
    case IDC_BTN_REFRESH:
        StartRefreshDevices();
        break;
    case IDC_BTN_EJECT:
        StartSafeEject();
        break;
    case IDC_BTN_SCAN_BLOCKERS:
        StartScanBlockers();
        break;
    case IDC_BTN_CANCEL:
        m_cancelFlag.store(true);
        SetStatusText(L"Cancelling current operation...");
        AppendLog(L"Cancel requested by user.");
        break;
    case IDC_BTN_ADMIN:
        RelaunchAsAdmin();
        break;
    case IDC_BTN_REASON_EXPLORER:
        StartCloseExplorerAndRetry();
        break;
    case IDC_BTN_REASON_SERVICE:
        StartForceDismountAndEject(L"Windows Service");
        break;
    case IDC_BTN_REASON_KILL_APP:
        StartKillSelectedAppAndRetry();
        break;
    case IDC_BTN_REASON_DISMOUNT:
        StartForceDismountAndEject(L"Force Dismount");
        break;
    case IDC_BTN_REASON_OFFLINE:
        StartTakeDiskOffline();
        break;
    }
}

void MainWindow::OnDeviceChange(WPARAM wParam) {
    if (!m_busy.load() && (wParam == DBT_DEVICEARRIVAL || wParam == DBT_DEVICEREMOVECOMPLETE || wParam == DBT_DEVNODES_CHANGED)) {
        StartRefreshDevices();
    }
}

void MainWindow::OnDestroy() {
    m_cancelFlag.store(true);
    JoinWorkerIfDone();
}

void MainWindow::JoinWorkerIfDone() {
    if (m_worker.joinable()) {
        m_worker.join();
    }
}

void MainWindow::UpdateUiState() {
    bool busy = m_busy.load();
    bool hasDisk = (GetSelectedDiskIndex() >= 0);
    bool hasBlocker = (GetSelectedBlockerIndex() >= 0);

    EnableWindow(m_btnRefresh, !busy);
    EnableWindow(m_btnEject, !busy && hasDisk);
    EnableWindow(m_btnScan, !busy && hasDisk);
    EnableWindow(m_btnCancel, busy);
    EnableWindow(m_btnReasonExplorer, !busy && hasDisk);
    EnableWindow(m_btnReasonService, !busy && hasDisk);
    EnableWindow(m_btnReasonKillApp, !busy && hasDisk && hasBlocker);
    EnableWindow(m_btnReasonDismount, !busy && hasDisk);
    EnableWindow(m_btnReasonOffline, !busy && hasDisk);
}

int MainWindow::GetSelectedDiskIndex() const {
    int idx = ListView_GetNextItem(m_listDevices, -1, LVNI_SELECTED);
    if (idx < 0 || static_cast<size_t>(idx) >= m_disks.size()) return -1;
    return idx;
}

int MainWindow::GetSelectedBlockerIndex() const {
    int idx = ListView_GetNextItem(m_listBlockers, -1, LVNI_SELECTED);
    if (idx < 0 || static_cast<size_t>(idx) >= m_blockers.size()) return -1;
    return idx;
}

void MainWindow::PopulateDevicesList(const std::vector<UsbDiskInfo>& disks) {
    m_disks = disks;
    ListView_DeleteAllItems(m_listDevices);

    for (size_t i = 0; i < m_disks.size(); ++i) {
        const auto& d = m_disks[i];
        std::wstring diskCol = std::to_wstring(d.diskNumber);
        std::wstring letters = d.FormatDriveLetters();
        std::wstring sizeStr = d.FormatSize();
        std::wstring statusStr = d.isOffline ? L"Offline" : L"Online";

        LVITEMW item = {};
        item.mask = LVIF_TEXT;
        item.iItem = static_cast<int>(i);
        item.pszText = const_cast<wchar_t*>(diskCol.c_str());
        int row = ListView_InsertItem(m_listDevices, &item);

        ListView_SetItemText(m_listDevices, row, 1, const_cast<wchar_t*>(d.friendlyName.c_str()));
        ListView_SetItemText(m_listDevices, row, 2, const_cast<wchar_t*>(letters.c_str()));
        ListView_SetItemText(m_listDevices, row, 3, const_cast<wchar_t*>(d.mediaTypeDesc.c_str()));
        ListView_SetItemText(m_listDevices, row, 4, const_cast<wchar_t*>(sizeStr.c_str()));
        ListView_SetItemText(m_listDevices, row, 5, const_cast<wchar_t*>(statusStr.c_str()));
    }

    if (!m_disks.empty()) {
        ListView_SetItemState(m_listDevices, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        SetStatusText(L"Found " + std::to_wstring(m_disks.size()) + L" USB storage device(s).");
    } else {
        SetStatusText(L"No external USB drives detected.");
    }
}

void MainWindow::PopulateBlockersList(const BlockerDiagReport& report) {
    m_blockers = report.blockers;
    ListView_DeleteAllItems(m_listBlockers);

    for (size_t i = 0; i < m_blockers.size(); ++i) {
        const auto& b = m_blockers[i];
        std::wstring pidStr = std::to_wstring(b.pid);
        std::wstring catStr = L"User App";
        if (b.category == BlockerCategory::Explorer) catStr = L"File Explorer";
        else if (b.category == BlockerCategory::WindowsService) catStr = L"Windows Service";
        else if (b.category == BlockerCategory::SystemKernel) catStr = L"System";

        LVITEMW item = {};
        item.mask = LVIF_TEXT;
        item.iItem = static_cast<int>(i);
        item.pszText = const_cast<wchar_t*>(b.processName.c_str());
        int row = ListView_InsertItem(m_listBlockers, &item);

        ListView_SetItemText(m_listBlockers, row, 1, const_cast<wchar_t*>(pidStr.c_str()));
        ListView_SetItemText(m_listBlockers, row, 2, const_cast<wchar_t*>(catStr.c_str()));
        ListView_SetItemText(m_listBlockers, row, 3, const_cast<wchar_t*>(b.openPath.c_str()));
    }
}

void MainWindow::AppendLog(const std::wstring& line) {
    if (!m_editLog || line.empty()) return;
    std::wstring formatted = L"[" + CurrentTimestamp() + L"] " + line + L"\r\n";
    int len = GetWindowTextLengthW(m_editLog);
    SendMessageW(m_editLog, EM_SETSEL, len, len);
    SendMessageW(m_editLog, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(formatted.c_str()));
}

void MainWindow::SetStatusText(const std::wstring& text) {
    if (m_lblStatus) SetWindowTextW(m_lblStatus, text.c_str());
}

void MainWindow::SetAdviceText(const std::wstring& text) {
    if (m_lblAdvice) SetWindowTextW(m_lblAdvice, text.c_str());
}

void MainWindow::PostProgress(int pct, const std::wstring& statusLine, const std::wstring& logLine) {
    auto* payload = new ProgressPayload{pct, statusLine, logLine};
    PostMessageW(m_hwnd, WM_APP_EJECT_PROGRESS, 0, reinterpret_cast<LPARAM>(payload));
}

void MainWindow::StartRefreshDevices() {
    if (m_busy.load()) return;
    JoinWorkerIfDone();
    m_busy.store(true);
    m_cancelFlag.store(false);
    UpdateUiState();
    SetStatusText(L"Enumerating USB storage devices...");

    m_worker = std::thread([this]() {
        auto* disks = new std::vector<UsbDiskInfo>(EnumerateUsbDisks());
        PostMessageW(m_hwnd, WM_APP_DEVICES_LOADED, 0, reinterpret_cast<LPARAM>(disks));
    });
}

void MainWindow::StartSafeEject() {
    int idx = GetSelectedDiskIndex();
    if (idx < 0 || m_busy.load()) return;
    UsbDiskInfo disk = m_disks[static_cast<size_t>(idx)];

    JoinWorkerIfDone();
    m_busy.store(true);
    m_cancelFlag.store(false);
    SendMessageW(m_progress, PBM_SETPOS, 0, 0);
    UpdateUiState();
    AppendLog(L"--- Starting Safe Eject for Disk " + std::to_wstring(disk.diskNumber) + L" (" + disk.friendlyName + L") ---");

    m_worker = std::thread([this, disk]() {
        auto cb = [this](int pct, const std::wstring& st, const std::wstring& lg) {
            PostProgress(pct, st, lg);
        };

        EjectResult res = RunSafeEjectPipeline(disk, kDefaultTimeoutMs, m_cancelFlag, cb);
        auto* done = new EjectDonePayload();
        done->result = res;
        done->diskNumber = disk.diskNumber;

        if (!m_cancelFlag.load() &&
            (res.outcome == EjectOutcome::BlockedByOpenHandles || res.outcome == EjectOutcome::Vetoed)) {
            PostProgress(90, L"Scanning for processes using the drive...", L"[Diag] Scanning open handles on drive...");
            done->diag = DiagnoseDiskBlockers(disk, kDiagTimeoutMs, m_cancelFlag);
            done->ranDiag = true;
        }

        PostMessageW(m_hwnd, WM_APP_EJECT_DONE, 0, reinterpret_cast<LPARAM>(done));
    });
}

void MainWindow::StartScanBlockers() {
    int idx = GetSelectedDiskIndex();
    if (idx < 0 || m_busy.load()) return;
    UsbDiskInfo disk = m_disks[static_cast<size_t>(idx)];

    JoinWorkerIfDone();
    m_busy.store(true);
    m_cancelFlag.store(false);
    SendMessageW(m_progress, PBM_SETPOS, 20, 0);
    UpdateUiState();
    SetStatusText(L"Scanning open handles on " + disk.friendlyName + L"...");
    AppendLog(L"Scanning open handles on Disk " + std::to_wstring(disk.diskNumber) + L"...");

    m_worker = std::thread([this, disk]() {
        auto* report = new BlockerDiagReport(DiagnoseDiskBlockers(disk, kDiagTimeoutMs, m_cancelFlag));
        PostMessageW(m_hwnd, WM_APP_DIAG_DONE, 0, reinterpret_cast<LPARAM>(report));
    });
}

void MainWindow::StartCloseExplorerAndRetry() {
    int idx = GetSelectedDiskIndex();
    if (idx < 0 || m_busy.load()) return;
    UsbDiskInfo disk = m_disks[static_cast<size_t>(idx)];

    JoinWorkerIfDone();
    m_busy.store(true);
    m_cancelFlag.store(false);
    UpdateUiState();
    AppendLog(L"--- Closing File Explorer windows on drive & retrying Safe Eject ---");

    m_worker = std::thread([this, disk]() {
        auto cb = [this](int pct, const std::wstring& st, const std::wstring& lg) {
            PostProgress(pct, st, lg);
        };
        CloseExplorerWindowsForDisk(disk, cb);
        Sleep(400);

        EjectResult res = RunSafeEjectPipeline(disk, kDefaultTimeoutMs, m_cancelFlag, cb);
        auto* done = new EjectDonePayload();
        done->result = res;
        done->diskNumber = disk.diskNumber;
        if (!m_cancelFlag.load() &&
            (res.outcome == EjectOutcome::BlockedByOpenHandles || res.outcome == EjectOutcome::Vetoed)) {
            done->diag = DiagnoseDiskBlockers(disk, kDiagTimeoutMs, m_cancelFlag);
            done->ranDiag = true;
        }
        PostMessageW(m_hwnd, WM_APP_EJECT_DONE, 0, reinterpret_cast<LPARAM>(done));
    });
}

void MainWindow::StartForceDismountAndEject(const wchar_t* reasonLabel) {
    int idx = GetSelectedDiskIndex();
    if (idx < 0 || m_busy.load()) return;
    UsbDiskInfo disk = m_disks[static_cast<size_t>(idx)];

    int ans = MessageBoxW(
        m_hwnd,
        L"This will flush all pending write buffers and force-dismount the volume(s) before ejecting.\n"
        L"Any open file handles on the drive will be invalidated (unsaved work in apps using the drive could be lost).\n\nContinue?",
        reasonLabel,
        MB_YESNO | MB_ICONWARNING);
    if (ans != IDYES) return;

    JoinWorkerIfDone();
    m_busy.store(true);
    m_cancelFlag.store(false);
    UpdateUiState();
    AppendLog(std::wstring(L"--- ") + reasonLabel + L": Flushing & Force Dismounting ---");

    m_worker = std::thread([this, disk]() {
        auto cb = [this](int pct, const std::wstring& st, const std::wstring& lg) {
            PostProgress(pct, st, lg);
        };
        EjectResult res = RunForceFlushDismountAndEject(disk, kDefaultTimeoutMs, m_cancelFlag, cb);
        auto* done = new EjectDonePayload();
        done->result = res;
        done->diskNumber = disk.diskNumber;
        PostMessageW(m_hwnd, WM_APP_EJECT_DONE, 0, reinterpret_cast<LPARAM>(done));
    });
}

void MainWindow::StartKillSelectedAppAndRetry() {
    int diskIdx = GetSelectedDiskIndex();
    int blkIdx = GetSelectedBlockerIndex();
    if (diskIdx < 0 || blkIdx < 0 || m_busy.load()) return;

    UsbDiskInfo disk = m_disks[static_cast<size_t>(diskIdx)];
    BlockerInfo blk = m_blockers[static_cast<size_t>(blkIdx)];

    if (blk.category == BlockerCategory::SystemKernel || blk.category == BlockerCategory::WindowsService) {
        MessageBoxW(
            m_hwnd,
            L"The selected process is a Windows system/service process and should not be terminated directly.\n"
            L"Use 'Windows Service (Flush & Dismount)' instead.",
            L"Cannot Terminate System Process",
            MB_OK | MB_ICONINFORMATION);
        return;
    }

    std::wstring prompt = L"Terminate '" + blk.processName + L"' (PID " + std::to_wstring(blk.pid) +
                          L") and retry Safe Eject?\nUnsaved data in that application will be lost.";
    if (MessageBoxW(m_hwnd, prompt.c_str(), L"Confirm Terminate Process", MB_YESNO | MB_ICONWARNING) != IDYES) {
        return;
    }

    JoinWorkerIfDone();
    m_busy.store(true);
    m_cancelFlag.store(false);
    UpdateUiState();
    AppendLog(L"--- Terminating " + blk.processName + L" (PID " + std::to_wstring(blk.pid) + L") & retrying ---");

    m_worker = std::thread([this, disk, blk]() {
        auto cb = [this](int pct, const std::wstring& st, const std::wstring& lg) {
            PostProgress(pct, st, lg);
        };

        HANDLE hProc = OpenProcess(PROCESS_TERMINATE, FALSE, blk.pid);
        if (hProc) {
            TerminateProcess(hProc, 1);
            WaitForSingleObject(hProc, 3000);
            CloseHandle(hProc);
            PostProgress(20, L"Terminated " + blk.processName + L". Retrying Safe Eject...",
                         L"[Kill] Terminated PID " + std::to_wstring(blk.pid));
        } else {
            PostProgress(20, L"Could not terminate " + blk.processName + L" (try Run as Administrator).",
                         L"[Kill] OpenProcess(PROCESS_TERMINATE) failed for PID " + std::to_wstring(blk.pid));
        }

        EjectResult res = RunSafeEjectPipeline(disk, kDefaultTimeoutMs, m_cancelFlag, cb);
        auto* done = new EjectDonePayload();
        done->result = res;
        done->diskNumber = disk.diskNumber;
        if (!m_cancelFlag.load() &&
            (res.outcome == EjectOutcome::BlockedByOpenHandles || res.outcome == EjectOutcome::Vetoed)) {
            done->diag = DiagnoseDiskBlockers(disk, kDiagTimeoutMs, m_cancelFlag);
            done->ranDiag = true;
        }
        PostMessageW(m_hwnd, WM_APP_EJECT_DONE, 0, reinterpret_cast<LPARAM>(done));
    });
}

void MainWindow::StartTakeDiskOffline() {
    int idx = GetSelectedDiskIndex();
    if (idx < 0 || m_busy.load()) return;
    UsbDiskInfo disk = m_disks[static_cast<size_t>(idx)];

    if (!IsProcessElevated()) {
        MessageBoxW(m_hwnd, L"Taking a disk offline requires Administrator privileges.\nClick 'Run as Administrator' first.",
                    L"Administrator Required", MB_OK | MB_ICONINFORMATION);
        return;
    }

    int ans = MessageBoxW(
        m_hwnd,
        L"This will flush all volume buffers, dismount all partitions, and set the disk OFFLINE.\n"
        L"Once offline, Windows cannot write to the disk and it is safe to unplug.\n\nContinue?",
        L"Take Disk Offline (Safe Fallback)",
        MB_YESNO | MB_ICONQUESTION);
    if (ans != IDYES) return;

    JoinWorkerIfDone();
    m_busy.store(true);
    m_cancelFlag.store(false);
    UpdateUiState();
    AppendLog(L"--- Taking Disk " + std::to_wstring(disk.diskNumber) + L" Offline ---");

    m_worker = std::thread([this, disk]() {
        auto cb = [this](int pct, const std::wstring& st, const std::wstring& lg) {
            PostProgress(pct, st, lg);
        };
        EjectResult res = RunTakeDiskOffline(disk, m_cancelFlag, cb);
        auto* done = new EjectDonePayload();
        done->result = res;
        done->diskNumber = disk.diskNumber;
        PostMessageW(m_hwnd, WM_APP_EJECT_DONE, 0, reinterpret_cast<LPARAM>(done));
    });
}

void MainWindow::RelaunchAsAdmin() {
    wchar_t exePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exePath, ARRAYSIZE(exePath)) == 0) return;

    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.lpVerb = L"runas";
    sei.lpFile = exePath;
    sei.nShow = SW_SHOWNORMAL;

    if (ShellExecuteExW(&sei)) {
        PostMessageW(m_hwnd, WM_CLOSE, 0, 0);
    }
}
