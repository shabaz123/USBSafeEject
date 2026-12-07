#pragma once

#include <windows.h>
#include <cfgmgr32.h>
#include <cstdint>
#include <string>
#include <vector>

struct UsbVolumeInfo {
    std::wstring volumeGuidPath; // e.g. \\?\Volume{...}\ (with trailing backslash)
    std::wstring devicePathNoSlash; // e.g. \\?\Volume{...} or \\.\G:
    std::wstring driveLetter;    // e.g. G: (empty if no drive letter)
    std::wstring mountPoint;     // e.g. G:\ (empty if unmounted)
    std::wstring label;          // e.g. Surface Backup
    std::wstring fileSystem;     // e.g. NTFS, exFAT
    std::wstring ntDeviceName;   // e.g. \Device\HarddiskVolume12
    uint64_t totalBytes = 0;
    uint64_t freeBytes = 0;
};

struct UsbDiskInfo {
    DWORD diskNumber = 0;
    std::wstring friendlyName;   // e.g. WD Elements AE 2689
    std::wstring mediaTypeDesc;  // e.g. USB Fixed (SSD/HDD) or USB Removable
    std::wstring busTypeDesc;    // e.g. USB
    std::wstring devicePath;     // \\?\usbstor#disk...
    std::wstring diskInstanceId; // PNP instance ID of disk
    std::wstring ejectInstanceId;// PNP instance ID of ejectable USB parent
    DEVINST diskDevInst = 0;
    DEVINST ejectDevInst = 0;
    uint64_t sizeBytes = 0;
    bool removableMedia = false;
    bool isOffline = false;
    std::vector<UsbVolumeInfo> volumes;

    std::wstring FormatDriveLetters() const;
    std::wstring FormatSize() const;
};

// Enumerates all currently attached USB storage disks and their mounted volumes.
// Safe to call from a background thread; never hangs on normal storage queries.
std::vector<UsbDiskInfo> EnumerateUsbDisks();

// Formats a byte count into human-readable GB / TB / MB.
std::wstring FormatBytesHuman(uint64_t bytes);
