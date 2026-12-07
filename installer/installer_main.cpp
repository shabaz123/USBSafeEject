#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shellapi.h>

#include <algorithm>
#include <string>
#include <vector>

#define IDI_APPICON     101
#define IDR_PAYLOAD_EXE 201

#define IDC_LBL_TITLE       2001
#define IDC_LBL_DESC        2002
#define IDC_RAD_PERUSER     2003
#define IDC_RAD_ALLUSERS    2004
#define IDC_EDIT_DIR        2005
#define IDC_BTN_BROWSE      2006
#define IDC_CHK_STARTMENU   2007
#define IDC_CHK_DESKTOP     2008
#define IDC_CHK_LAUNCH      2009
#define IDC_BTN_INSTALL     2010
#define IDC_BTN_CANCEL      2011

namespace {

constexpr wchar_t kAppName[] = L"USB Safe Eject";
constexpr wchar_t kExeName[] = L"UsbSafeEject.exe";
constexpr wchar_t kUninstName[] = L"Uninstall.exe";
constexpr wchar_t kUninstKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\UsbSafeEject";
constexpr wchar_t kAppVersion[] = L"1.0.0";

int ScaleDpi(int px, UINT dpi) {
    return MulDiv(px, static_cast<int>(dpi), 96);
}

bool IsElevated() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION elev = {};
    DWORD len = 0;
    bool ok = GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &len) && elev.TokenIsElevated != 0;
    CloseHandle(tok);
    return ok;
}

std::wstring GetKnownFolder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::wstring res;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) {
        res = p;
        CoTaskMemFree(p);
    }
    return res;
}

bool CreateShortcut(const std::wstring& lnkPath, const std::wstring& targetPath, const std::wstring& workDir, const std::wstring& desc) {
    IShellLinkW* psl = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&psl))) || !psl) {
        return false;
    }
    psl->SetPath(targetPath.c_str());
    psl->SetWorkingDirectory(workDir.c_str());
    psl->SetDescription(desc.c_str());
    psl->SetIconLocation(targetPath.c_str(), 0);

    IPersistFile* ppf = nullptr;
    bool ok = false;
    if (SUCCEEDED(psl->QueryInterface(IID_PPV_ARGS(&ppf))) && ppf) {
        ok = SUCCEEDED(ppf->Save(lnkPath.c_str(), TRUE));
        ppf->Release();
    }
    psl->Release();
    return ok;
}

bool CreateDirRecursive(const std::wstring& path) {
    int err = SHCreateDirectoryExW(nullptr, path.c_str(), nullptr);
    return err == ERROR_SUCCESS || err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS;
}

bool WriteResourceToFile(HINSTANCE hInst, int resId, const std::wstring& outPath, DWORD& outBytes) {
    HRSRC hr = FindResourceW(hInst, MAKEINTRESOURCEW(resId), RT_RCDATA);
    if (!hr) return false;
    DWORD sz = SizeofResource(hInst, hr);
    HGLOBAL hg = LoadResource(hInst, hr);
    if (!hg || sz == 0) return false;
    const void* data = LockResource(hg);
    if (!data) return false;

    HANDLE hf = CreateFileW(outPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    BOOL ok = WriteFile(hf, data, sz, &written, nullptr);
    CloseHandle(hf);
    outBytes = written;
    return ok && written == sz;
}

std::wstring RegReadStr(HKEY root, const wchar_t* subkey, const wchar_t* valName) {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &hk) != ERROR_SUCCESS) return L"";
    wchar_t buf[1024] = {};
    DWORD sz = sizeof(buf);
    DWORD type = 0;
    std::wstring out;
    if (RegQueryValueExW(hk, valName, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &sz) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ)) {
        out = buf;
    }
    RegCloseKey(hk);
    return out;
}

void RegWriteStr(HKEY hk, const wchar_t* name, const std::wstring& val) {
    RegSetValueExW(hk, name, 0, REG_SZ,
                   reinterpret_cast<const BYTE*>(val.c_str()),
                   static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
}

int RunUninstall(bool silent) {
    bool hklmFound = !RegReadStr(HKEY_LOCAL_MACHINE, kUninstKey, L"InstallLocation").empty();
    HKEY root = hklmFound ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    std::wstring installDir = RegReadStr(root, kUninstKey, L"InstallLocation");

    if (hklmFound && !IsElevated()) {
        wchar_t selfPath[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, selfPath, ARRAYSIZE(selfPath));
        SHELLEXECUTEINFOW sei = {};
        sei.cbSize = sizeof(sei);
        sei.lpVerb = L"runas";
        sei.lpFile = selfPath;
        sei.lpParameters = L"/uninstall";
        sei.nShow = SW_SHOWNORMAL;
        if (ShellExecuteExW(&sei)) return 0;
        return 1;
    }

    if (!silent) {
        int ans = MessageBoxW(
            nullptr,
            L"Uninstall USB Safe Eject from your computer?\nThis will remove the application and its shortcuts.",
            L"Uninstall USB Safe Eject",
            MB_YESNO | MB_ICONQUESTION);
        if (ans != IDYES) return 0;
    }

    // Remove shortcuts
    std::wstring smDir = GetKnownFolder(hklmFound ? FOLDERID_CommonPrograms : FOLDERID_Programs);
    if (!smDir.empty()) DeleteFileW((smDir + L"\\USB Safe Eject.lnk").c_str());

    std::wstring deskDir = GetKnownFolder(hklmFound ? FOLDERID_PublicDesktop : FOLDERID_Desktop);
    if (!deskDir.empty()) DeleteFileW((deskDir + L"\\USB Safe Eject.lnk").c_str());

    // Remove registry entry
    RegDeleteTreeW(root, kUninstKey);

    if (!installDir.empty()) {
        DeleteFileW((installDir + L"\\" + kExeName).c_str());
        std::wstring uninstPath = installDir + L"\\" + kUninstName;
        // Schedule self-deletion after exit via cmd /c ping/del
        std::wstring cmd = L"/c ping 127.0.0.1 -n 2 > nul & del /f /q \"" + uninstPath + L"\" & rmdir \"" + installDir + L"\"";
        ShellExecuteW(nullptr, L"open", L"cmd.exe", cmd.c_str(), nullptr, SW_HIDE);
    }

    if (!silent) {
        MessageBoxW(nullptr, L"USB Safe Eject has been uninstalled.", L"Uninstall Complete", MB_OK | MB_ICONINFORMATION);
    }
    return 0;
}

class InstallerWindow {
public:
    bool Create(HINSTANCE hInst, int nCmdShow);
    HWND Handle() const { return m_hwnd; }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    void OnCreate();
    void OnInstall();
    void OnBrowse();
    void UpdateDefaultDir();

    HINSTANCE m_hInst = nullptr;
    HWND m_hwnd = nullptr;
    HFONT m_font = nullptr;
    HFONT m_titleFont = nullptr;
    UINT m_dpi = 96;

    HWND m_radPerUser = nullptr;
    HWND m_radAllUsers = nullptr;
    HWND m_editDir = nullptr;
    HWND m_chkStartMenu = nullptr;
    HWND m_chkDesktop = nullptr;
    HWND m_chkLaunch = nullptr;
};

bool InstallerWindow::Create(HINSTANCE hInst, int nCmdShow) {
    m_hInst = hInst;
    HICON hBig = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
                                                GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    HICON hSmall = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
                                                  GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = L"UsbSafeEjectInstallerWnd";
    wc.hIcon = hBig;
    wc.hIconSm = hSmall;
    if (!RegisterClassExW(&wc)) return false;

    UINT dpi = GetDpiForSystem();
    int w = ScaleDpi(520, dpi);
    int h = ScaleDpi(385, dpi);
    RECT wa = {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int x = wa.left + ((wa.right - wa.left) - w) / 2;
    int y = wa.top + ((wa.bottom - wa.top) - h) / 2;

    m_hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"Install USB Safe Eject",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        x, y, w, h, nullptr, nullptr, hInst, this);
    if (!m_hwnd) return false;

    ShowWindow(m_hwnd, nCmdShow);
    UpdateWindow(m_hwnd);
    return true;
}

LRESULT CALLBACK InstallerWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    InstallerWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<InstallerWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->m_hwnd = hwnd;
    } else {
        self = reinterpret_cast<InstallerWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT InstallerWindow::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE:
        OnCreate();
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDC_RAD_PERUSER:
        case IDC_RAD_ALLUSERS:
            UpdateDefaultDir();
            break;
        case IDC_BTN_BROWSE:
            OnBrowse();
            break;
        case IDC_BTN_INSTALL:
            OnInstall();
            break;
        case IDC_BTN_CANCEL:
            PostMessageW(m_hwnd, WM_CLOSE, 0, 0);
            break;
        }
        return 0;
    case WM_DESTROY:
        if (m_font) DeleteObject(m_font);
        if (m_titleFont) DeleteObject(m_titleFont);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(m_hwnd, msg, wParam, lParam);
}

void InstallerWindow::OnCreate() {
    m_dpi = GetDpiForWindow(m_hwnd);
    m_font = CreateFontW(-ScaleDpi(12, m_dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                         DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                         CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    m_titleFont = CreateFontW(-ScaleDpi(16, m_dpi), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

    auto s = [this](int px) { return ScaleDpi(px, m_dpi); };
    const int pad = s(18);
    const int w = s(470);
    int y = s(16);

    HWND lblTitle = CreateWindowExW(0, L"STATIC", L"USB Safe Eject Utility (v1.0.0)",
        WS_CHILD | WS_VISIBLE, pad, y, w, s(26), m_hwnd, reinterpret_cast<HMENU>(IDC_LBL_TITLE), m_hInst, nullptr);
    SendMessageW(lblTitle, WM_SETFONT, reinterpret_cast<WPARAM>(m_titleFont), TRUE);
    y += s(30);

    HWND lblDesc = CreateWindowExW(0, L"STATIC",
        L"Safely ejects external USB SSDs, HDDs, and flash drives on Windows 11 with timeout protection and blocker diagnostics.",
        WS_CHILD | WS_VISIBLE, pad, y, w, s(34), m_hwnd, reinterpret_cast<HMENU>(IDC_LBL_DESC), m_hInst, nullptr);
    SendMessageW(lblDesc, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);
    y += s(42);

    m_radPerUser = CreateWindowExW(0, L"BUTTON", L"Install for current user only (recommended, no admin prompt)",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTORADIOBUTTON | WS_GROUP,
        pad, y, w, s(24), m_hwnd, reinterpret_cast<HMENU>(IDC_RAD_PERUSER), m_hInst, nullptr);
    SendMessageW(m_radPerUser, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);
    y += s(26);

    m_radAllUsers = CreateWindowExW(0, L"BUTTON", L"Install for all users (Program Files, requires Administrator)",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTORADIOBUTTON,
        pad, y, w, s(24), m_hwnd, reinterpret_cast<HMENU>(IDC_RAD_ALLUSERS), m_hInst, nullptr);
    SendMessageW(m_radAllUsers, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);
    SendMessageW(m_radPerUser, BM_SETCHECK, BST_CHECKED, 0);
    y += s(34);

    int btnBrowseW = s(86);
    m_editDir = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
        pad, y, w - btnBrowseW - s(8), s(26), m_hwnd, reinterpret_cast<HMENU>(IDC_EDIT_DIR), m_hInst, nullptr);
    SendMessageW(m_editDir, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);

    HWND btnBrowse = CreateWindowExW(0, L"BUTTON", L"Browse...",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
        pad + w - btnBrowseW, y - s(1), btnBrowseW, s(28), m_hwnd, reinterpret_cast<HMENU>(IDC_BTN_BROWSE), m_hInst, nullptr);
    SendMessageW(btnBrowse, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);
    y += s(36);

    m_chkStartMenu = CreateWindowExW(0, L"BUTTON", L"Create Start Menu shortcut",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
        pad, y, w, s(24), m_hwnd, reinterpret_cast<HMENU>(IDC_CHK_STARTMENU), m_hInst, nullptr);
    SendMessageW(m_chkStartMenu, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);
    SendMessageW(m_chkStartMenu, BM_SETCHECK, BST_CHECKED, 0);
    y += s(26);

    m_chkDesktop = CreateWindowExW(0, L"BUTTON", L"Create Desktop shortcut",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
        pad, y, w, s(24), m_hwnd, reinterpret_cast<HMENU>(IDC_CHK_DESKTOP), m_hInst, nullptr);
    SendMessageW(m_chkDesktop, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);
    SendMessageW(m_chkDesktop, BM_SETCHECK, BST_CHECKED, 0);
    y += s(26);

    m_chkLaunch = CreateWindowExW(0, L"BUTTON", L"Launch USB Safe Eject after installation",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
        pad, y, w, s(24), m_hwnd, reinterpret_cast<HMENU>(IDC_CHK_LAUNCH), m_hInst, nullptr);
    SendMessageW(m_chkLaunch, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);
    SendMessageW(m_chkLaunch, BM_SETCHECK, BST_CHECKED, 0);
    y += s(38);

    int btnW = s(105);
    int btnH = s(30);
    HWND btnInstall = CreateWindowExW(0, L"BUTTON", L"Install",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
        pad + w - btnW * 2 - s(10), y, btnW, btnH, m_hwnd, reinterpret_cast<HMENU>(IDC_BTN_INSTALL), m_hInst, nullptr);
    SendMessageW(btnInstall, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);

    HWND btnCancel = CreateWindowExW(0, L"BUTTON", L"Cancel",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
        pad + w - btnW, y, btnW, btnH, m_hwnd, reinterpret_cast<HMENU>(IDC_BTN_CANCEL), m_hInst, nullptr);
    SendMessageW(btnCancel, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);

    UpdateDefaultDir();
}

void InstallerWindow::UpdateDefaultDir() {
    bool allUsers = (SendMessageW(m_radAllUsers, BM_GETCHECK, 0, 0) == BST_CHECKED);
    std::wstring base = allUsers
        ? GetKnownFolder(FOLDERID_ProgramFiles)
        : (GetKnownFolder(FOLDERID_LocalAppData) + L"\\Programs");
    SetWindowTextW(m_editDir, (base + L"\\UsbSafeEject").c_str());
}

void InstallerWindow::OnBrowse() {
    IFileDialog* pfd = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pfd))) && pfd) {
        DWORD opts = 0;
        pfd->GetOptions(&opts);
        pfd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        if (SUCCEEDED(pfd->Show(m_hwnd))) {
            IShellItem* psi = nullptr;
            if (SUCCEEDED(pfd->GetResult(&psi)) && psi) {
                PWSTR path = nullptr;
                if (SUCCEEDED(psi->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                    SetWindowTextW(m_editDir, (std::wstring(path) + L"\\UsbSafeEject").c_str());
                    CoTaskMemFree(path);
                }
                psi->Release();
            }
        }
        pfd->Release();
    }
}

void InstallerWindow::OnInstall() {
    bool allUsers = (SendMessageW(m_radAllUsers, BM_GETCHECK, 0, 0) == BST_CHECKED);
    if (allUsers && !IsElevated()) {
        wchar_t selfPath[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, selfPath, ARRAYSIZE(selfPath));
        SHELLEXECUTEINFOW sei = {};
        sei.cbSize = sizeof(sei);
        sei.lpVerb = L"runas";
        sei.lpFile = selfPath;
        sei.nShow = SW_SHOWNORMAL;
        if (ShellExecuteExW(&sei)) {
            PostMessageW(m_hwnd, WM_CLOSE, 0, 0);
        }
        return;
    }

    wchar_t dirBuf[MAX_PATH] = {};
    GetWindowTextW(m_editDir, dirBuf, ARRAYSIZE(dirBuf));
    std::wstring installDir = dirBuf;
    while (!installDir.empty() && installDir.back() == L'\\') installDir.pop_back();
    if (installDir.empty()) return;

    if (!CreateDirRecursive(installDir)) {
        MessageBoxW(m_hwnd, L"Could not create installation folder. Check permissions or choose another folder.",
                    L"Install Error", MB_OK | MB_ICONERROR);
        return;
    }

    std::wstring exePath = installDir + L"\\" + kExeName;
    DWORD exeBytes = 0;
    if (!WriteResourceToFile(m_hInst, IDR_PAYLOAD_EXE, exePath, exeBytes)) {
        MessageBoxW(m_hwnd, L"Failed to write UsbSafeEject.exe (make sure it is not currently running).",
                    L"Install Error", MB_OK | MB_ICONERROR);
        return;
    }

    // Copy installer as Uninstall.exe
    wchar_t selfPath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, selfPath, ARRAYSIZE(selfPath));
    std::wstring uninstPath = installDir + L"\\" + kUninstName;
    CopyFileW(selfPath, uninstPath.c_str(), FALSE);

    // Shortcuts
    if (SendMessageW(m_chkStartMenu, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        std::wstring smDir = GetKnownFolder(allUsers ? FOLDERID_CommonPrograms : FOLDERID_Programs);
        if (!smDir.empty()) {
            CreateShortcut(smDir + L"\\USB Safe Eject.lnk", exePath, installDir, L"Safely eject external USB drives");
        }
    }
    if (SendMessageW(m_chkDesktop, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        std::wstring deskDir = GetKnownFolder(allUsers ? FOLDERID_PublicDesktop : FOLDERID_Desktop);
        if (!deskDir.empty()) {
            CreateShortcut(deskDir + L"\\USB Safe Eject.lnk", exePath, installDir, L"Safely eject external USB drives");
        }
    }

    // Register in Windows Installed Apps (Add/Remove Programs)
    HKEY root = allUsers ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    HKEY hk = nullptr;
    if (RegCreateKeyExW(root, kUninstKey, 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
        RegWriteStr(hk, L"DisplayName", kAppName);
        RegWriteStr(hk, L"DisplayVersion", kAppVersion);
        RegWriteStr(hk, L"Publisher", L"Local Utility");
        RegWriteStr(hk, L"DisplayIcon", exePath + L",0");
        RegWriteStr(hk, L"InstallLocation", installDir);
        RegWriteStr(hk, L"UninstallString", L"\"" + uninstPath + L"\" /uninstall");
        DWORD kb = std::max<DWORD>(1, exeBytes / 1024);
        RegSetValueExW(hk, L"EstimatedSize", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&kb), sizeof(kb));
        DWORD one = 1;
        RegSetValueExW(hk, L"NoModify", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&one), sizeof(one));
        RegSetValueExW(hk, L"NoRepair", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&one), sizeof(one));
        RegCloseKey(hk);
    }

    bool launch = (SendMessageW(m_chkLaunch, BM_GETCHECK, 0, 0) == BST_CHECKED);
    MessageBoxW(m_hwnd,
                (std::wstring(L"USB Safe Eject has been installed to:\n") + installDir).c_str(),
                L"Installation Complete",
                MB_OK | MB_ICONINFORMATION);

    if (launch) {
        ShellExecuteW(nullptr, L"open", exePath.c_str(), nullptr, installDir.c_str(), SW_SHOWNORMAL);
    }
    PostMessageW(m_hwnd, WM_CLOSE, 0, 0);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR lpCmdLine, int nCmdShow) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    std::wstring cmd = lpCmdLine ? lpCmdLine : L"";
    if (cmd.find(L"/uninstall") != std::wstring::npos || cmd.find(L"-uninstall") != std::wstring::npos) {
        int rc = RunUninstall(cmd.find(L"/quiet") != std::wstring::npos);
        CoUninitialize();
        return rc;
    }

    InstallerWindow win;
    if (!win.Create(hInstance, nCmdShow)) {
        CoUninitialize();
        return 1;
    }

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(win.Handle(), &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    CoUninitialize();
    return static_cast<int>(msg.wParam);
}
