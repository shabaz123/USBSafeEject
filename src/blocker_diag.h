#pragma once

#include "usb_discovery.h"
#include <atomic>
#include <string>
#include <vector>

enum class BlockerCategory {
    Explorer,
    WindowsService,
    UserApp,
    SystemKernel
};

struct BlockerInfo {
    DWORD pid = 0;
    std::wstring processName;
    std::wstring exePath;
    std::wstring openPath;
    BlockerCategory category = BlockerCategory::UserApp;
    bool isKillableUserApp = false;
};

struct BlockerDiagReport {
    std::vector<BlockerInfo> blockers;
    bool hasPagefile = false;
    bool timedOut = false;
    bool scannedElevated = false;
    std::wstring adviceSummary;
};

// Scans for processes holding open disk-file/directory handles on any volume of `disk`,
// as well as system blockers (like pagefiles). Always completes within `timeoutMs`.
BlockerDiagReport DiagnoseDiskBlockers(
    const UsbDiskInfo& disk,
    int timeoutMs,
    std::atomic_bool& cancelFlag);
