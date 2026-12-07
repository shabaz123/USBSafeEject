#include "blocker_diag.h"
#include "eject_engine.h"

#include <winternl.h>
#include <psapi.h>

#include <algorithm>
#include <cwctype>
#include <map>
#include <set>
#include <utility>

namespace {

constexpr SYSTEM_INFORMATION_CLASS kSystemExtendedHandleInformation =
    static_cast<SYSTEM_INFORMATION_CLASS>(64);

struct SYSTEM_HANDLE_TABLE_ENTRY_INFO_EX_LOCAL {
    PVOID Object;
    ULONG_PTR UniqueProcessId;
    ULONG_PTR HandleValue;
    ULONG GrantedAccess;
    USHORT CreatorBackTraceIndex;
    USHORT ObjectTypeIndex;
    ULONG HandleAttributes;
    ULONG Reserved;
};

struct SYSTEM_HANDLE_INFORMATION_EX_LOCAL {
    ULONG_PTR NumberOfHandles;
    ULONG_PTR Reserved;
    SYSTEM_HANDLE_TABLE_ENTRY_INFO_EX_LOCAL Handles[1];
};

using PFN_NtQuerySystemInformation = NTSTATUS(NTAPI*)(
    SYSTEM_INFORMATION_CLASS SystemInformationClass,
    PVOID SystemInformation,
    ULONG SystemInformationLength,
    PULONG ReturnLength);

std::wstring ToLower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

std::wstring BaseFileName(const std::wstring& path) {
    size_t pos = path.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? path : path.substr(pos + 1);
}

BlockerCategory ClassifyProcess(const std::wstring& procNameLower, DWORD pid) {
    if (pid == 0 || pid == 4) {
        return BlockerCategory::SystemKernel;
    }
    if (procNameLower == L"explorer.exe") {
        return BlockerCategory::Explorer;
    }
    if (procNameLower == L"searchindexer.exe" ||
        procNameLower == L"searchprotocolhost.exe" ||
        procNameLower == L"msmpeng.exe" ||
        procNameLower == L"svchost.exe" ||
        procNameLower == L"vssvc.exe" ||
        procNameLower == L"defrag.exe") {
        return BlockerCategory::WindowsService;
    }
    return BlockerCategory::UserApp;
}

bool CheckPagefileOnDisk(const UsbDiskInfo& disk) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management",
                      0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return false;
    }

    wchar_t buf[2048] = {};
    DWORD bufSize = sizeof(buf);
    DWORD type = 0;
    bool found = false;
    if (RegQueryValueExW(hKey, L"ExistingPageFiles", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &bufSize) == ERROR_SUCCESS &&
        (type == REG_MULTI_SZ || type == REG_SZ)) {
        const wchar_t* p = buf;
        while (*p) {
            std::wstring entry = ToLower(p);
            for (const auto& v : disk.volumes) {
                if (!v.driveLetter.empty()) {
                    std::wstring prefix = ToLower(v.driveLetter) + L"\\";
                    if (entry.find(prefix) != std::wstring::npos) {
                        found = true;
                        break;
                    }
                }
            }
            if (found || type == REG_SZ) break;
            p += wcslen(p) + 1;
        }
    }
    RegCloseKey(hKey);
    return found;
}

} // namespace

BlockerDiagReport DiagnoseDiskBlockers(
    const UsbDiskInfo& disk,
    int timeoutMs,
    std::atomic_bool& cancelFlag)
{
    BlockerDiagReport report;
    report.scannedElevated = IsProcessElevated();
    report.hasPagefile = CheckPagefileOnDisk(disk);

    // Build list of target NT device prefixes (e.g. \device\harddiskvolume12)
    std::vector<std::pair<std::wstring, std::wstring>> targetPrefixes; // (ntLower, displayPrefix e.g. G:)
    for (const auto& v : disk.volumes) {
        if (!v.ntDeviceName.empty()) {
            std::wstring disp = v.driveLetter.empty() ? v.volumeGuidPath : v.driveLetter;
            targetPrefixes.emplace_back(ToLower(v.ntDeviceName), disp);
        }
    }

    if (targetPrefixes.empty()) {
        report.adviceSummary = L"No mounted volumes with NT device paths were found to scan.";
        return report;
    }

    HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll");
    auto pNtQuerySystemInformation = hNtdll
        ? reinterpret_cast<PFN_NtQuerySystemInformation>(GetProcAddress(hNtdll, "NtQuerySystemInformation"))
        : nullptr;

    if (!pNtQuerySystemInformation) {
        report.adviceSummary = L"Could not resolve NtQuerySystemInformation.";
        return report;
    }

    ULONG bufSize = 1024 * 1024;
    std::vector<BYTE> buffer;
    NTSTATUS status = 0;
    for (int tries = 0; tries < 6; ++tries) {
        buffer.resize(bufSize);
        ULONG retLen = 0;
        status = pNtQuerySystemInformation(kSystemExtendedHandleInformation, buffer.data(), bufSize, &retLen);
        if (status == 0) break;
        if (status == static_cast<NTSTATUS>(0xC0000004L)) { // STATUS_INFO_LENGTH_MISMATCH
            bufSize = (retLen > bufSize) ? (retLen + 65536) : (bufSize * 2);
            continue;
        }
        break;
    }

    if (status != 0) {
        report.adviceSummary = L"Failed to query system handles (NTSTATUS " + std::to_wstring(status) + L").";
        return report;
    }

    const auto* handleInfo = reinterpret_cast<const SYSTEM_HANDLE_INFORMATION_EX_LOCAL*>(buffer.data());
    const ULONG_PTR totalHandles = handleInfo->NumberOfHandles;
    const DWORD selfPid = GetCurrentProcessId();
    const ULONGLONG startTick = GetTickCount64();

    struct ProcCacheEntry {
        HANDLE hProc = nullptr;
        std::wstring exePath;
        std::wstring procName;
        bool openFailed = false;
    };
    std::map<DWORD, ProcCacheEntry> procCache;
    std::set<std::pair<DWORD, std::wstring>> seen;

    // Infer the File object type index once we see our first FILE_TYPE_DISK handle,
    // or simply skip obviously unrelated handles by checking OpenProcess + DuplicateHandle + GetFileType.
    USHORT knownFileTypeIndex = 0;
    bool haveFileTypeIndex = false;

    for (ULONG_PTR i = 0; i < totalHandles; ++i) {
        if ((i & 0xFF) == 0) {
            if (cancelFlag.load()) break;
            if (static_cast<int>(GetTickCount64() - startTick) >= timeoutMs) {
                report.timedOut = true;
                break;
            }
        }

        const auto& entry = handleInfo->Handles[i];
        DWORD pid = static_cast<DWORD>(entry.UniqueProcessId);
        if (pid == 0 || pid == 4 || pid == selfPid) {
            continue;
        }
        if (haveFileTypeIndex && entry.ObjectTypeIndex != knownFileTypeIndex) {
            continue;
        }

        auto& pc = procCache[pid];
        if (pc.openFailed) continue;
        if (pc.hProc == nullptr) {
            pc.hProc = OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!pc.hProc) {
                pc.openFailed = true;
                continue;
            }
            wchar_t exeBuf[MAX_PATH] = {};
            DWORD exeLen = ARRAYSIZE(exeBuf);
            if (QueryFullProcessImageNameW(pc.hProc, 0, exeBuf, &exeLen)) {
                pc.exePath = exeBuf;
                pc.procName = BaseFileName(pc.exePath);
            } else {
                pc.procName = L"PID " + std::to_wstring(pid);
            }
        }

        HANDLE hDup = nullptr;
        if (!DuplicateHandle(pc.hProc,
                             reinterpret_cast<HANDLE>(entry.HandleValue),
                             GetCurrentProcess(),
                             &hDup,
                             0,
                             FALSE,
                             DUPLICATE_SAME_ACCESS)) {
            continue;
        }

        // CRITICAL: Only call GetFinalPathNameByHandleW on FILE_TYPE_DISK handles
        // so we never block on named pipes, console handles, or sockets.
        DWORD ftype = GetFileType(hDup);
        if (ftype == FILE_TYPE_DISK) {
            if (!haveFileTypeIndex) {
                knownFileTypeIndex = entry.ObjectTypeIndex;
                haveFileTypeIndex = true;
            }

            wchar_t pathBuf[1024] = {};
            DWORD pathLen = GetFinalPathNameByHandleW(hDup, pathBuf, ARRAYSIZE(pathBuf), VOLUME_NAME_NT);
            if (pathLen > 0 && pathLen < ARRAYSIZE(pathBuf)) {
                std::wstring ntPath(pathBuf, pathLen);
                std::wstring ntLower = ToLower(ntPath);

                for (const auto& [ntPrefix, dispPrefix] : targetPrefixes) {
                    if (ntLower.rfind(ntPrefix, 0) == 0 &&
                        (ntLower.size() == ntPrefix.size() || ntLower[ntPrefix.size()] == L'\\')) {
                        std::wstring friendlyPath = dispPrefix + ntPath.substr(ntPrefix.size());
                        if (friendlyPath.size() == 2 && friendlyPath[1] == L':') {
                            friendlyPath += L"\\";
                        }

                        if (seen.emplace(pid, friendlyPath).second) {
                            BlockerInfo bi;
                            bi.pid = pid;
                            bi.processName = pc.procName;
                            bi.exePath = pc.exePath;
                            bi.openPath = friendlyPath;
                            bi.category = ClassifyProcess(ToLower(pc.procName), pid);
                            bi.isKillableUserApp = (bi.category == BlockerCategory::UserApp);
                            report.blockers.push_back(std::move(bi));
                        }
                        break;
                    }
                }
            }
        }
        CloseHandle(hDup);
    }

    for (auto& [pid, pc] : procCache) {
        if (pc.hProc) CloseHandle(pc.hProc);
    }

    // Build clear, actionable user advice
    if (report.hasPagefile) {
        report.adviceSummary = L"Windows has an active paging file on this drive. Disable it in System Properties > Performance > Virtual Memory before ejecting.";
    } else if (!report.blockers.empty()) {
        bool hasExplorer = false;
        bool hasService = false;
        bool hasUserApp = false;
        for (const auto& b : report.blockers) {
            if (b.category == BlockerCategory::Explorer) hasExplorer = true;
            else if (b.category == BlockerCategory::WindowsService) hasService = true;
            else if (b.category == BlockerCategory::UserApp) hasUserApp = true;
        }
        if (hasExplorer && !hasUserApp && !hasService) {
            report.adviceSummary = L"File Explorer has open folder/tab handles on this drive. Close those Explorer windows and click Retry, or use 'Close Explorer Windows & Retry' below.";
        } else if (hasUserApp) {
            report.adviceSummary = L"Close the listed application(s) using the drive and click Retry. If an app won't close, select a reason/action below.";
        } else {
            report.adviceSummary = L"A Windows background service is using the drive. Use 'Flush & Force Dismount' or 'Run as Administrator' below.";
        }
    } else if (!report.scannedElevated) {
        report.adviceSummary = L"No non-elevated user processes found holding handles. A Windows service or elevated process may be using the drive — try 'Run as Administrator' or 'Flush & Force Dismount'.";
    } else {
        report.adviceSummary = L"No open file handles found. A kernel filter driver or pending cache flush may be holding the device — try 'Flush & Force Dismount' or 'Take Disk Offline'.";
    }

    return report;
}
