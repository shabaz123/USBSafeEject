#pragma once

#include "usb_discovery.h"
#include <atomic>
#include <functional>
#include <string>
#include <vector>

enum class EjectOutcome {
    Success,
    BlockedByOpenHandles,
    Vetoed,
    AccessDeniedNeedsAdmin,
    TimedOut,
    Cancelled,
    Failed
};

struct EjectResult {
    EjectOutcome outcome = EjectOutcome::Failed;
    std::wstring summary;
    std::wstring detail;
    std::wstring vetoTypeStr;
    std::wstring vetoName;
    std::vector<std::wstring> busyDriveLetters; // e.g. L"G:", L"H:"
    bool tookOffline = false;
};

using ProgressCallback = std::function<void(int percent, const std::wstring& statusLine, const std::wstring& logLine)>;

// Runs the multi-stage safe eject pipeline (Standard PnP Eject -> Flush+Lock+Dismount+Eject)
// with finite timeouts and cancellation support.
EjectResult RunSafeEjectPipeline(
    const UsbDiskInfo& disk,
    int perStageTimeoutMs,
    std::atomic_bool& cancelFlag,
    const ProgressCallback& onProgress);

// Cleanly closes File Explorer windows/tabs whose location is on any volume of `disk`.
// Returns the number of Explorer windows closed.
int CloseExplorerWindowsForDisk(
    const UsbDiskInfo& disk,
    const ProgressCallback& onProgress);

// Flushes all volumes, issues FSCTL_DISMOUNT_VOLUME (invalidating open handles after flush),
// and retries CM_Request_Device_EjectW.
EjectResult RunForceFlushDismountAndEject(
    const UsbDiskInfo& disk,
    int timeoutMs,
    std::atomic_bool& cancelFlag,
    const ProgressCallback& onProgress);

// Flushes all volumes, dismounts them, and sets the disk OFFLINE via IOCTL_DISK_SET_DISK_ATTRIBUTES.
// Requires Administrator privileges.
EjectResult RunTakeDiskOffline(
    const UsbDiskInfo& disk,
    std::atomic_bool& cancelFlag,
    const ProgressCallback& onProgress);

// Returns true if the current process is running with Administrator privileges.
bool IsProcessElevated();
