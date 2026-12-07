#include "eject_engine.h"

#include <winioctl.h>
#include <shlobj.h>
#include <exdisp.h>
#include <shlwapi.h>
#include <comdef.h>

#include <algorithm>
#include <cwctype>
#include <memory>
#include <thread>

namespace {

std::wstring Win32ErrorMessage(DWORD err) {
    if (err == 0) return L"Success";
    wchar_t* buf = nullptr;
    DWORD len = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::wstring msg;
    if (len && buf) {
        msg.assign(buf, len);
        LocalFree(buf);
        while (!msg.empty() && (msg.back() == L'\r' || msg.back() == L'\n' || msg.back() == L' ')) {
            msg.pop_back();
        }
    } else {
        msg = L"Error " + std::to_wstring(err);
    }
    return msg;
}

std::wstring ConfigRetToString(CONFIGRET cr) {
    switch (cr) {
        case CR_SUCCESS: return L"CR_SUCCESS";
        case CR_REMOVE_VETOED: return L"CR_REMOVE_VETOED";
        case CR_ACCESS_DENIED: return L"CR_ACCESS_DENIED";
        case CR_INVALID_DEVNODE: return L"CR_INVALID_DEVNODE";
        case CR_NOT_DISABLEABLE: return L"CR_NOT_DISABLEABLE";
        default: return L"CONFIGRET(" + std::to_wstring(cr) + L")";
    }
}

std::wstring VetoTypeToString(PNP_VETO_TYPE vt) {
    switch (vt) {
        case PNP_VetoTypeUnknown: return L"Unknown";
        case PNP_VetoLegacyDevice: return L"Legacy Device";
        case PNP_VetoPendingClose: return L"Pending Close";
        case PNP_VetoWindowsApp: return L"Windows Application";
        case PNP_VetoWindowsService: return L"Windows Service";
        case PNP_VetoOutstandingOpen: return L"Outstanding Open Handle";
        case PNP_VetoDevice: return L"Device Driver";
        case PNP_VetoDriver: return L"Kernel Driver";
        case PNP_VetoIllegalDeviceRequest: return L"Illegal Device Request";
        case PNP_VetoInsufficientPower: return L"Insufficient Power";
        case PNP_VetoNonDisableable: return L"Non-Disableable Device";
        case PNP_VetoLegacyDriver: return L"Legacy Driver";
        case PNP_VetoInsufficientRights: return L"Insufficient Rights (Admin required)";
        default: return L"VetoType(" + std::to_wstring(static_cast<int>(vt)) + L")";
    }
}

struct CmEjectAttempt {
    bool finished = false;
    CONFIGRET cr = CR_FAILURE;
    PNP_VETO_TYPE vetoType = PNP_VetoTypeUnknown;
    std::wstring vetoName;
};

// Runs CM_Request_Device_EjectW with a finite timeout so a hung PnP driver cannot freeze the app.
bool RequestDeviceEjectWithTimeout(
    DEVINST devInst,
    int timeoutMs,
    std::atomic_bool& cancelFlag,
    CmEjectAttempt& outAttempt,
    const ProgressCallback& onProgress,
    int basePct,
    int endPct)
{
    auto sharedState = std::make_shared<CmEjectAttempt>();
    auto doneEvent = std::make_shared<HANDLE>(CreateEventW(nullptr, TRUE, FALSE, nullptr));

    std::thread([devInst, sharedState, doneEvent]() {
        wchar_t vetoNameBuf[MAX_PATH] = {};
        PNP_VETO_TYPE vetoType = PNP_VetoTypeUnknown;
        CONFIGRET cr = CM_Request_Device_EjectW(devInst, &vetoType, vetoNameBuf, ARRAYSIZE(vetoNameBuf), 0);
        sharedState->cr = cr;
        sharedState->vetoType = vetoType;
        sharedState->vetoName = vetoNameBuf;
        sharedState->finished = true;
        if (*doneEvent) {
            SetEvent(*doneEvent);
        }
    }).detach();

    const int stepMs = 100;
    int elapsed = 0;
    while (elapsed < timeoutMs) {
        if (cancelFlag.load()) {
            if (*doneEvent) CloseHandle(*doneEvent);
            return false;
        }
        if (*doneEvent && WaitForSingleObject(*doneEvent, stepMs) == WAIT_OBJECT_0) {
            outAttempt = *sharedState;
            CloseHandle(*doneEvent);
            return true;
        }
        elapsed += stepMs;
        if (onProgress && (elapsed % 1000 == 0)) {
            int pct = basePct + ((endPct - basePct) * elapsed) / timeoutMs;
            int remSec = (timeoutMs - elapsed + 999) / 1000;
            onProgress(pct, L"Waiting for Windows PnP eject (" + std::to_wstring(remSec) + L"s left)...", L"");
        }
    }

    if (*doneEvent) CloseHandle(*doneEvent);
    outAttempt.finished = false;
    return false;
}

std::wstring VolumeOpenPath(const UsbVolumeInfo& v) {
    if (!v.driveLetter.empty()) {
        return L"\\\\.\\" + v.driveLetter; // e.g. \\.\G:
    }
    return v.devicePathNoSlash;
}

std::wstring ToLower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

} // namespace

bool IsProcessElevated() {
    HANDLE hToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken)) {
        return false;
    }
    TOKEN_ELEVATION elev = {};
    DWORD retLen = 0;
    bool elevated = false;
    if (GetTokenInformation(hToken, TokenElevation, &elev, sizeof(elev), &retLen)) {
        elevated = (elev.TokenIsElevated != 0);
    }
    CloseHandle(hToken);
    return elevated;
}

EjectResult RunSafeEjectPipeline(
    const UsbDiskInfo& disk,
    int perStageTimeoutMs,
    std::atomic_bool& cancelFlag,
    const ProgressCallback& onProgress)
{
    EjectResult res;
    DEVINST targetDevInst = disk.ejectDevInst ? disk.ejectDevInst : disk.diskDevInst;

    if (onProgress) {
        onProgress(10, L"Stage 1/2: Requesting Windows PnP safe eject...",
                   L"[Stage 1] Calling CM_Request_Device_EjectW on " + disk.ejectInstanceId);
    }

    CmEjectAttempt attempt1;
    bool completed = RequestDeviceEjectWithTimeout(
        targetDevInst, perStageTimeoutMs, cancelFlag, attempt1, onProgress, 10, 45);

    if (cancelFlag.load()) {
        res.outcome = EjectOutcome::Cancelled;
        res.summary = L"Eject cancelled by user.";
        return res;
    }

    if (!completed) {
        res.outcome = EjectOutcome::TimedOut;
        res.summary = L"Windows PnP eject timed out after " + std::to_wstring(perStageTimeoutMs / 1000) + L" seconds.";
        res.detail = L"The USB storage driver or Windows PnP manager did not respond within the finite timeout.";
        if (onProgress) onProgress(100, res.summary, L"[Stage 1] TIMED OUT.");
        return res;
    }

    if (attempt1.cr == CR_SUCCESS) {
        res.outcome = EjectOutcome::Success;
        res.summary = L"Safe to remove: " + disk.friendlyName;
        res.detail = L"Windows PnP safe eject succeeded on Stage 1.";
        if (onProgress) onProgress(100, res.summary, L"[Stage 1] CR_SUCCESS - Device safely ejected.");
        return res;
    }

    if (onProgress) {
        std::wstring msg = L"[Stage 1] Failed: " + ConfigRetToString(attempt1.cr);
        if (attempt1.cr == CR_REMOVE_VETOED) {
            msg += L" (" + VetoTypeToString(attempt1.vetoType) + L": " + attempt1.vetoName + L")";
        }
        onProgress(50, L"Stage 1 vetoed; trying Stage 2 (Flush, Lock & Dismount volumes)...", msg);
    }

    if (attempt1.cr == CR_ACCESS_DENIED || attempt1.vetoType == PNP_VetoInsufficientRights) {
        res.outcome = EjectOutcome::AccessDeniedNeedsAdmin;
        res.summary = L"Administrator privileges required to eject this device.";
        res.detail = L"Click 'Run as Administrator' to retry with elevated permissions.";
        return res;
    }

    // Stage 2: FlushFileBuffers + FSCTL_LOCK_VOLUME + FSCTL_DISMOUNT_VOLUME on each volume
    std::vector<HANDLE> lockedHandles;
    bool anyAccessDenied = false;
    bool anyBusy = false;

    const size_t volCount = disk.volumes.size();
    for (size_t i = 0; i < volCount; ++i) {
        if (cancelFlag.load()) {
            for (HANDLE h : lockedHandles) CloseHandle(h);
            res.outcome = EjectOutcome::Cancelled;
            res.summary = L"Eject cancelled by user.";
            return res;
        }

        const auto& v = disk.volumes[i];
        std::wstring volPath = VolumeOpenPath(v);
        std::wstring dispName = v.driveLetter.empty() ? v.volumeGuidPath : v.driveLetter;

        if (onProgress) {
            int pct = 55 + static_cast<int>((25 * i) / (volCount ? volCount : 1));
            onProgress(pct, L"Flushing & locking volume " + dispName + L"...",
                       L"[Stage 2] Opening " + dispName + L" (" + volPath + L")");
        }

        HANDLE hVol = CreateFileW(
            volPath.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);

        if (hVol == INVALID_HANDLE_VALUE) {
            DWORD err = GetLastError();
            if (onProgress) {
                onProgress(60, L"Cannot open " + dispName,
                           L"[Stage 2] CreateFileW failed on " + dispName + L": " + Win32ErrorMessage(err));
            }
            if (err == ERROR_ACCESS_DENIED) {
                anyAccessDenied = true;
            } else {
                anyBusy = true;
                if (!v.driveLetter.empty()) res.busyDriveLetters.push_back(v.driveLetter);
            }
            continue;
        }

        // Flush filesystem write buffers first (always safe!)
        if (FlushFileBuffers(hVol)) {
            if (onProgress) onProgress(65, L"Flushed buffers on " + dispName, L"[Stage 2] FlushFileBuffers succeeded on " + dispName);
        } else {
            DWORD err = GetLastError();
            if (onProgress) onProgress(65, L"Flush warning on " + dispName, L"[Stage 2] FlushFileBuffers on " + dispName + L": " + Win32ErrorMessage(err));
        }

        // Try FSCTL_LOCK_VOLUME up to 3 times
        bool locked = false;
        DWORD lockErr = 0;
        for (int retry = 0; retry < 3; ++retry) {
            if (cancelFlag.load()) break;
            DWORD bytesRet = 0;
            if (DeviceIoControl(hVol, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &bytesRet, nullptr)) {
                locked = true;
                break;
            }
            lockErr = GetLastError();
            Sleep(350);
        }

        if (!locked) {
            if (onProgress) {
                onProgress(70, L"Volume " + dispName + L" is in use.",
                           L"[Stage 2] FSCTL_LOCK_VOLUME failed on " + dispName + L": " + Win32ErrorMessage(lockErr));
            }
            CloseHandle(hVol);
            anyBusy = true;
            if (!v.driveLetter.empty()) res.busyDriveLetters.push_back(v.driveLetter);
            continue;
        }

        // Dismount cleanly while locked
        DWORD bytesRet = 0;
        if (DeviceIoControl(hVol, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &bytesRet, nullptr)) {
            if (onProgress) onProgress(75, L"Dismounted " + dispName, L"[Stage 2] FSCTL_DISMOUNT_VOLUME succeeded on " + dispName);
        }

        if (disk.removableMedia) {
            DeviceIoControl(hVol, IOCTL_STORAGE_EJECT_MEDIA, nullptr, 0, nullptr, 0, &bytesRet, nullptr);
        }

        lockedHandles.push_back(hVol);
    }

    // Close locked volume handles before calling CM_Request_Device_EjectW so PnP can remove the devnode cleanly
    for (HANDLE h : lockedHandles) {
        CloseHandle(h);
    }
    lockedHandles.clear();

    if (cancelFlag.load()) {
        res.outcome = EjectOutcome::Cancelled;
        res.summary = L"Eject cancelled by user.";
        return res;
    }

    if (anyBusy) {
        res.outcome = EjectOutcome::BlockedByOpenHandles;
        res.vetoTypeStr = VetoTypeToString(attempt1.vetoType);
        res.vetoName = attempt1.vetoName;
        res.summary = L"Drive is in use and cannot be locked cleanly.";
        res.detail = L"One or more programs or Windows services have open handles on this drive.";
        if (onProgress) onProgress(100, res.summary, L"[Stage 2] Volume lock failed due to open handles.");
        return res;
    }

    if (anyAccessDenied && !IsProcessElevated()) {
        res.outcome = EjectOutcome::AccessDeniedNeedsAdmin;
        res.summary = L"Access denied when flushing/locking volumes.";
        res.detail = L"Try running as Administrator so the utility can lock and dismount all volumes.";
        if (onProgress) onProgress(100, res.summary, L"[Stage 2] ERROR_ACCESS_DENIED (not elevated).");
        return res;
    }

    // Retry CM_Request_Device_EjectW after flushing & dismounting
    if (onProgress) {
        onProgress(82, L"Retrying Windows PnP eject after volume dismount...",
                   L"[Stage 2] Retrying CM_Request_Device_EjectW...");
    }

    CmEjectAttempt attempt2;
    completed = RequestDeviceEjectWithTimeout(
        targetDevInst, perStageTimeoutMs, cancelFlag, attempt2, onProgress, 82, 98);

    if (cancelFlag.load()) {
        res.outcome = EjectOutcome::Cancelled;
        res.summary = L"Eject cancelled by user.";
        return res;
    }

    if (!completed) {
        res.outcome = EjectOutcome::TimedOut;
        res.summary = L"PnP eject retry timed out.";
        res.detail = L"Volumes were flushed and dismounted, but PnP eject did not complete in time.";
        return res;
    }

    if (attempt2.cr == CR_SUCCESS) {
        res.outcome = EjectOutcome::Success;
        res.summary = L"Safe to remove: " + disk.friendlyName;
        res.detail = L"Volumes flushed/dismounted and PnP safe eject succeeded.";
        if (onProgress) onProgress(100, res.summary, L"[Stage 2] CR_SUCCESS - Device safely ejected.");
        return res;
    }

    res.outcome = EjectOutcome::Vetoed;
    res.vetoTypeStr = VetoTypeToString(attempt2.vetoType);
    res.vetoName = attempt2.vetoName;
    res.summary = L"Windows vetoed safe eject (" + res.vetoTypeStr + L").";
    res.detail = attempt2.vetoName.empty() ? L"No veto target name reported by Windows." : (L"Veto target: " + attempt2.vetoName);
    if (onProgress) {
        onProgress(100, res.summary, L"[Stage 2] Vetoed: " + res.vetoTypeStr + L" - " + attempt2.vetoName);
    }
    return res;
}

int CloseExplorerWindowsForDisk(
    const UsbDiskInfo& disk,
    const ProgressCallback& onProgress)
{
    int closedCount = 0;
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool shouldUninit = SUCCEEDED(hrCo);

    IShellWindows* pShellWindows = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&pShellWindows));
    if (SUCCEEDED(hr) && pShellWindows) {
        long count = 0;
        pShellWindows->get_Count(&count);

        // Collect matching windows first (closing changes collection indices)
        std::vector<IWebBrowserApp*> toClose;
        for (long i = 0; i < count; ++i) {
            VARIANT vIdx;
            VariantInit(&vIdx);
            vIdx.vt = VT_I4;
            vIdx.lVal = i;

            IDispatch* pDisp = nullptr;
            if (SUCCEEDED(pShellWindows->Item(vIdx, &pDisp)) && pDisp) {
                IWebBrowserApp* pBrowser = nullptr;
                if (SUCCEEDED(pDisp->QueryInterface(IID_PPV_ARGS(&pBrowser))) && pBrowser) {
                    BSTR bstrUrl = nullptr;
                    if (SUCCEEDED(pBrowser->get_LocationURL(&bstrUrl)) && bstrUrl) {
                        std::wstring url(bstrUrl, SysStringLen(bstrUrl));
                        SysFreeString(bstrUrl);

                        // Convert file:///G:/... to local path
                        wchar_t localPath[MAX_PATH] = {};
                        DWORD pathLen = ARRAYSIZE(localPath);
                        if (SUCCEEDED(PathCreateFromUrlW(url.c_str(), localPath, &pathLen, 0))) {
                            std::wstring lowerPath = ToLower(localPath);
                            for (const auto& vol : disk.volumes) {
                                if (!vol.driveLetter.empty()) {
                                    std::wstring prefix = ToLower(vol.driveLetter); // "g:"
                                    if (lowerPath.rfind(prefix, 0) == 0) {
                                        pBrowser->AddRef();
                                        toClose.push_back(pBrowser);
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    pBrowser->Release();
                }
                pDisp->Release();
            }
        }

        for (IWebBrowserApp* pBrowser : toClose) {
            if (SUCCEEDED(pBrowser->Quit())) {
                ++closedCount;
            }
            pBrowser->Release();
        }
        pShellWindows->Release();
    }

    if (shouldUninit) {
        CoUninitialize();
    }

    if (onProgress) {
        onProgress(30, L"Closed " + std::to_wstring(closedCount) + L" File Explorer window(s).",
                   L"[Explorer] Closed " + std::to_wstring(closedCount) + L" Explorer window(s) viewing target drive.");
    }
    return closedCount;
}

EjectResult RunForceFlushDismountAndEject(
    const UsbDiskInfo& disk,
    int timeoutMs,
    std::atomic_bool& cancelFlag,
    const ProgressCallback& onProgress)
{
    EjectResult res;
    bool anyAccessDenied = false;

    for (size_t i = 0; i < disk.volumes.size(); ++i) {
        if (cancelFlag.load()) {
            res.outcome = EjectOutcome::Cancelled;
            res.summary = L"Cancelled by user.";
            return res;
        }
        const auto& v = disk.volumes[i];
        std::wstring volPath = VolumeOpenPath(v);
        std::wstring dispName = v.driveLetter.empty() ? v.volumeGuidPath : v.driveLetter;

        HANDLE hVol = CreateFileW(
            volPath.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);

        if (hVol == INVALID_HANDLE_VALUE) {
            DWORD err = GetLastError();
            if (err == ERROR_ACCESS_DENIED) anyAccessDenied = true;
            if (onProgress) {
                onProgress(40, L"Cannot open " + dispName,
                           L"[Force Dismount] Open " + dispName + L" failed: " + Win32ErrorMessage(err));
            }
            continue;
        }

        FlushFileBuffers(hVol);
        DWORD bytesRet = 0;
        if (DeviceIoControl(hVol, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &bytesRet, nullptr)) {
            if (onProgress) {
                onProgress(60, L"Flushed & dismounted " + dispName,
                           L"[Force Dismount] Flushed and dismounted " + dispName);
            }
        } else {
            DWORD err = GetLastError();
            if (err == ERROR_ACCESS_DENIED) anyAccessDenied = true;
            if (onProgress) {
                onProgress(60, L"Dismount failed on " + dispName,
                           L"[Force Dismount] FSCTL_DISMOUNT_VOLUME on " + dispName + L": " + Win32ErrorMessage(err));
            }
        }
        CloseHandle(hVol);
    }

    if (anyAccessDenied && !IsProcessElevated()) {
        res.outcome = EjectOutcome::AccessDeniedNeedsAdmin;
        res.summary = L"Administrator privileges required to force-dismount volumes.";
        res.detail = L"Click 'Run as Administrator' and retry.";
        return res;
    }

    DEVINST targetDevInst = disk.ejectDevInst ? disk.ejectDevInst : disk.diskDevInst;
    CmEjectAttempt attempt;
    if (!RequestDeviceEjectWithTimeout(targetDevInst, timeoutMs, cancelFlag, attempt, onProgress, 65, 98)) {
        res.outcome = cancelFlag.load() ? EjectOutcome::Cancelled : EjectOutcome::TimedOut;
        res.summary = cancelFlag.load() ? L"Cancelled." : L"PnP eject timed out after dismount.";
        return res;
    }

    if (attempt.cr == CR_SUCCESS) {
        res.outcome = EjectOutcome::Success;
        res.summary = L"Safe to remove: " + disk.friendlyName;
        res.detail = L"Volumes were flushed & dismounted, and Windows PnP eject succeeded.";
        if (onProgress) onProgress(100, res.summary, L"[Force Dismount] CR_SUCCESS - Device safely ejected.");
        return res;
    }

    res.outcome = EjectOutcome::Vetoed;
    res.vetoTypeStr = VetoTypeToString(attempt.vetoType);
    res.vetoName = attempt.vetoName;
    res.summary = L"PnP eject still vetoed (" + res.vetoTypeStr + L").";
    res.detail = L"You can use 'Take Disk Offline (Safe Fallback)' if you are running as Administrator.";
    return res;
}

EjectResult RunTakeDiskOffline(
    const UsbDiskInfo& disk,
    std::atomic_bool& cancelFlag,
    const ProgressCallback& onProgress)
{
    EjectResult res;
    if (!IsProcessElevated()) {
        res.outcome = EjectOutcome::AccessDeniedNeedsAdmin;
        res.summary = L"Administrator privileges required to take a disk offline.";
        res.detail = L"Click 'Run as Administrator' first.";
        return res;
    }

    // Flush & dismount all volumes first
    for (const auto& v : disk.volumes) {
        if (cancelFlag.load()) {
            res.outcome = EjectOutcome::Cancelled;
            res.summary = L"Cancelled.";
            return res;
        }
        std::wstring volPath = VolumeOpenPath(v);
        HANDLE hVol = CreateFileW(volPath.c_str(), GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hVol != INVALID_HANDLE_VALUE) {
            FlushFileBuffers(hVol);
            DWORD bytesRet = 0;
            DeviceIoControl(hVol, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &bytesRet, nullptr);
            CloseHandle(hVol);
        }
    }

    std::wstring physPath = L"\\\\.\\PhysicalDrive" + std::to_wstring(disk.diskNumber);
    if (onProgress) {
        onProgress(60, L"Taking PhysicalDrive" + std::to_wstring(disk.diskNumber) + L" offline...",
                   L"[Offline] Opening " + physPath);
    }

    HANDLE hDisk = CreateFileW(physPath.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (hDisk == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        res.outcome = (err == ERROR_ACCESS_DENIED) ? EjectOutcome::AccessDeniedNeedsAdmin : EjectOutcome::Failed;
        res.summary = L"Failed to open " + physPath;
        res.detail = Win32ErrorMessage(err);
        return res;
    }

    SET_DISK_ATTRIBUTES attrs = {};
    attrs.Version = sizeof(SET_DISK_ATTRIBUTES);
    attrs.Persist = FALSE;
    attrs.Attributes = DISK_ATTRIBUTE_OFFLINE;
    attrs.AttributesMask = DISK_ATTRIBUTE_OFFLINE;

    DWORD bytesRet = 0;
    BOOL ok = DeviceIoControl(hDisk, IOCTL_DISK_SET_DISK_ATTRIBUTES,
                              &attrs, sizeof(attrs), nullptr, 0, &bytesRet, nullptr);
    DWORD err = GetLastError();
    if (ok) {
        DeviceIoControl(hDisk, IOCTL_DISK_UPDATE_PROPERTIES, nullptr, 0, nullptr, 0, &bytesRet, nullptr);
    }
    CloseHandle(hDisk);

    if (ok) {
        res.outcome = EjectOutcome::Success;
        res.tookOffline = true;
        res.summary = L"Disk is now OFFLINE & flushed. Safe to unplug " + disk.friendlyName;
        res.detail = L"All volumes were flushed/dismounted and the disk was taken offline cleanly.";
        if (onProgress) onProgress(100, res.summary, L"[Offline] IOCTL_DISK_SET_DISK_ATTRIBUTES succeeded.");
    } else {
        res.outcome = EjectOutcome::Failed;
        res.summary = L"Failed to take disk offline.";
        res.detail = Win32ErrorMessage(err);
        if (onProgress) onProgress(100, res.summary, L"[Offline] Failed: " + res.detail);
    }
    return res;
}
