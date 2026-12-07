#include "usb_discovery.h"

#include <setupapi.h>
#include <winioctl.h>
#include <devguid.h>
#include <initguid.h>
#include <devpkey.h>

#include <algorithm>
#include <cwchar>
#include <map>
#include <memory>
#include <sstream>
#include <iomanip>

namespace {

struct UniqueHandle {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~UniqueHandle() {
        if (h != INVALID_HANDLE_VALUE && h != nullptr) {
            CloseHandle(h);
        }
    }
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE handle) : h(handle) {}
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
    bool valid() const { return h != INVALID_HANDLE_VALUE && h != nullptr; }
};

std::wstring AnsiToWide(const char* s) {
    if (!s || !*s) return L"";
    int len = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    if (len <= 1) return L"";
    std::wstring out(static_cast<size_t>(len - 1), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s, -1, out.data(), len);
    // Trim trailing/leading spaces
    while (!out.empty() && out.back() == L' ') out.pop_back();
    size_t first = out.find_first_not_of(L' ');
    if (first == std::wstring::npos) return L"";
    return out.substr(first);
}

std::wstring GetDevInstId(DEVINST devInst) {
    ULONG len = 0;
    if (CM_Get_Device_ID_Size(&len, devInst, 0) != CR_SUCCESS || len == 0) {
        return L"";
    }
    std::wstring buf(len + 1, L'\0');
    if (CM_Get_Device_IDW(devInst, buf.data(), len + 1, 0) != CR_SUCCESS) {
        return L"";
    }
    buf.resize(wcslen(buf.c_str()));
    return buf;
}

bool HasUsbAncestor(DEVINST devInst) {
    DEVINST cur = devInst;
    for (int depth = 0; depth < 8; ++depth) {
        std::wstring id = GetDevInstId(cur);
        if (id.rfind(L"USB\\", 0) == 0 || id.rfind(L"USBSTOR\\", 0) == 0 || id.rfind(L"UASP", 0) == 0) {
            return true;
        }
        DEVINST parent = 0;
        if (CM_Get_Parent(&parent, cur, 0) != CR_SUCCESS) {
            break;
        }
        cur = parent;
    }
    return false;
}

DEVINST FindEjectableAncestor(DEVINST diskDevInst) {
    DEVINST cur = diskDevInst;
    DEVINST best = diskDevInst;

    for (int depth = 0; depth < 8; ++depth) {
        std::wstring id = GetDevInstId(cur);
        // Stop before reaching USB Root Hub or PCI host controller
        if (id.rfind(L"USB\\ROOT_HUB", 0) == 0 || id.rfind(L"PCI\\", 0) == 0 || id.rfind(L"ACPI\\", 0) == 0) {
            break;
        }

        ULONG caps = 0;
        DEVPROPTYPE propType = 0;
        ULONG propSize = sizeof(caps);
        if (CM_Get_DevNode_PropertyW(cur, &DEVPKEY_Device_Capabilities, &propType,
                                     reinterpret_cast<PBYTE>(&caps), &propSize, 0) == CR_SUCCESS) {
            if ((caps & CM_DEVCAP_REMOVABLE) || (caps & CM_DEVCAP_EJECTSUPPORTED)) {
                best = cur;
            }
        }

        // If this is the USB\VID_... device node, that's typically the composite/storage parent
        if (id.rfind(L"USB\\VID_", 0) == 0) {
            best = cur;
        }

        DEVINST parent = 0;
        if (CM_Get_Parent(&parent, cur, 0) != CR_SUCCESS) {
            break;
        }
        cur = parent;
    }
    return best;
}

std::wstring QueryNtDeviceName(const std::wstring& dosNameNoSlash) {
    if (dosNameNoSlash.empty()) return L"";
    std::wstring buf(512, L'\0');
    DWORD n = QueryDosDeviceW(dosNameNoSlash.c_str(), buf.data(), static_cast<DWORD>(buf.size()));
    if (n == 0) return L"";
    buf.resize(wcslen(buf.c_str()));
    return buf;
}

std::map<DWORD, std::vector<UsbVolumeInfo>> EnumerateVolumesByDisk() {
    std::map<DWORD, std::vector<UsbVolumeInfo>> result;

    wchar_t volName[MAX_PATH] = {};
    HANDLE hFind = FindFirstVolumeW(volName, ARRAYSIZE(volName));
    if (hFind == INVALID_HANDLE_VALUE) {
        return result;
    }

    do {
        UsbVolumeInfo vi;
        vi.volumeGuidPath = volName; // ends with '\'
        vi.devicePathNoSlash = vi.volumeGuidPath;
        if (!vi.devicePathNoSlash.empty() && vi.devicePathNoSlash.back() == L'\\') {
            vi.devicePathNoSlash.pop_back();
        }

        UniqueHandle hVol(CreateFileW(
            vi.devicePathNoSlash.c_str(),
            0, // metadata-only query, works without admin
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr));

        if (!hVol.valid()) {
            continue;
        }

        // Map volume to physical disk number(s)
        BYTE extBuf[sizeof(VOLUME_DISK_EXTENTS) + 8 * sizeof(DISK_EXTENT)] = {};
        DWORD bytesRet = 0;
        if (!DeviceIoControl(hVol.h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
                             nullptr, 0, extBuf, sizeof(extBuf), &bytesRet, nullptr)) {
            continue;
        }

        const auto* extents = reinterpret_cast<const VOLUME_DISK_EXTENTS*>(extBuf);
        if (extents->NumberOfDiskExtents == 0) {
            continue;
        }

        // Get mount points / drive letters
        wchar_t pathsBuf[1024] = {};
        DWORD pathsLen = 0;
        if (GetVolumePathNamesForVolumeNameW(vi.volumeGuidPath.c_str(), pathsBuf, ARRAYSIZE(pathsBuf), &pathsLen)) {
            const wchar_t* p = pathsBuf;
            while (*p) {
                std::wstring mp = p;
                if (vi.mountPoint.empty()) {
                    vi.mountPoint = mp;
                }
                if (mp.size() >= 2 && mp[1] == L':') {
                    vi.driveLetter = mp.substr(0, 2); // e.g. "G:"
                }
                p += mp.size() + 1;
            }
        }

        if (!vi.driveLetter.empty()) {
            vi.ntDeviceName = QueryNtDeviceName(vi.driveLetter);
        } else {
            // Strip \\?\ prefix for QueryDosDeviceW on Volume{...}
            if (vi.devicePathNoSlash.rfind(L"\\\\?\\", 0) == 0) {
                vi.ntDeviceName = QueryNtDeviceName(vi.devicePathNoSlash.substr(4));
            }
        }

        wchar_t labelBuf[MAX_PATH] = {};
        wchar_t fsBuf[64] = {};
        const wchar_t* infoRoot = !vi.mountPoint.empty() ? vi.mountPoint.c_str() : vi.volumeGuidPath.c_str();
        if (GetVolumeInformationW(infoRoot, labelBuf, ARRAYSIZE(labelBuf), nullptr, nullptr, nullptr, fsBuf, ARRAYSIZE(fsBuf))) {
            vi.label = labelBuf;
            vi.fileSystem = fsBuf;
        }

        if (!vi.mountPoint.empty()) {
            ULARGE_INTEGER freeAvail = {}, totalBytes = {};
            if (GetDiskFreeSpaceExW(vi.mountPoint.c_str(), &freeAvail, &totalBytes, nullptr)) {
                vi.totalBytes = totalBytes.QuadPart;
                vi.freeBytes = freeAvail.QuadPart;
            }
        }

        for (DWORD i = 0; i < extents->NumberOfDiskExtents; ++i) {
            result[extents->Extents[i].DiskNumber].push_back(vi);
        }
    } while (FindNextVolumeW(hFind, volName, ARRAYSIZE(volName)));

    FindVolumeClose(hFind);
    return result;
}

} // namespace

std::wstring FormatBytesHuman(uint64_t bytes) {
    if (bytes == 0) return L"0 B";
    const wchar_t* units[] = { L"B", L"KB", L"MB", L"GB", L"TB" };
    double val = static_cast<double>(bytes);
    int unitIdx = 0;
    while (val >= 1024.0 && unitIdx < 4) {
        val /= 1024.0;
        ++unitIdx;
    }
    std::wostringstream oss;
    oss << std::fixed << std::setprecision(unitIdx >= 2 ? 1 : 0) << val << L" " << units[unitIdx];
    return oss.str();
}

std::wstring UsbDiskInfo::FormatDriveLetters() const {
    std::wstring out;
    for (const auto& v : volumes) {
        if (!v.driveLetter.empty()) {
            if (!out.empty()) out += L", ";
            out += v.driveLetter;
            if (!v.label.empty()) {
                out += L" (" + v.label + L")";
            }
        }
    }
    if (out.empty()) {
        if (!volumes.empty()) {
            return L"(Mounted/No Drive Letter)";
        }
        return L"(No Mounted Volumes)";
    }
    return out;
}

std::wstring UsbDiskInfo::FormatSize() const {
    return FormatBytesHuman(sizeBytes);
}

std::vector<UsbDiskInfo> EnumerateUsbDisks() {
    std::vector<UsbDiskInfo> disks;
    auto volumesByDisk = EnumerateVolumesByDisk();

    HDEVINFO hDevInfo = SetupDiGetClassDevsW(
        &GUID_DEVINTERFACE_DISK,
        nullptr,
        nullptr,
        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);

    if (hDevInfo == INVALID_HANDLE_VALUE) {
        return disks;
    }

    SP_DEVICE_INTERFACE_DATA ifData = {};
    ifData.cbSize = sizeof(ifData);

    for (DWORD index = 0; SetupDiEnumDeviceInterfaces(hDevInfo, nullptr, &GUID_DEVINTERFACE_DISK, index, &ifData); ++index) {
        DWORD reqSize = 0;
        SetupDiGetDeviceInterfaceDetailW(hDevInfo, &ifData, nullptr, 0, &reqSize, nullptr);
        if (reqSize == 0) continue;

        auto detailBuf = std::make_unique<BYTE[]>(reqSize);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detailBuf.get());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

        SP_DEVINFO_DATA devInfo = {};
        devInfo.cbSize = sizeof(devInfo);

        if (!SetupDiGetDeviceInterfaceDetailW(hDevInfo, &ifData, detail, reqSize, nullptr, &devInfo)) {
            continue;
        }

        UniqueHandle hDisk(CreateFileW(
            detail->DevicePath,
            0,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr));

        if (!hDisk.valid()) {
            continue;
        }

        STORAGE_DEVICE_NUMBER sdn = {};
        DWORD bytesRet = 0;
        if (!DeviceIoControl(hDisk.h, IOCTL_STORAGE_GET_DEVICE_NUMBER,
                             nullptr, 0, &sdn, sizeof(sdn), &bytesRet, nullptr)) {
            continue;
        }

        STORAGE_PROPERTY_QUERY spq = {};
        spq.PropertyId = StorageDeviceProperty;
        spq.QueryType = PropertyStandardQuery;
        BYTE propBuf[4096] = {};
        if (!DeviceIoControl(hDisk.h, IOCTL_STORAGE_QUERY_PROPERTY,
                             &spq, sizeof(spq), propBuf, sizeof(propBuf), &bytesRet, nullptr)) {
            continue;
        }

        const auto* desc = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(propBuf);
        bool isUsb = (desc->BusType == BusTypeUsb) || HasUsbAncestor(devInfo.DevInst);
        if (!isUsb) {
            continue;
        }

        UsbDiskInfo info;
        info.diskNumber = sdn.DeviceNumber;
        info.devicePath = detail->DevicePath;
        info.diskDevInst = devInfo.DevInst;
        info.diskInstanceId = GetDevInstId(devInfo.DevInst);
        info.ejectDevInst = FindEjectableAncestor(devInfo.DevInst);
        info.ejectInstanceId = GetDevInstId(info.ejectDevInst);
        info.removableMedia = (desc->RemovableMedia != FALSE);
        info.busTypeDesc = (desc->BusType == BusTypeUsb) ? L"USB" : L"USB Bridge";
        info.mediaTypeDesc = info.removableMedia ? L"USB Removable" : L"USB Fixed (SSD/HDD)";

        std::wstring vendor = (desc->VendorIdOffset && desc->VendorIdOffset < bytesRet)
            ? AnsiToWide(reinterpret_cast<const char*>(propBuf + desc->VendorIdOffset)) : L"";
        std::wstring product = (desc->ProductIdOffset && desc->ProductIdOffset < bytesRet)
            ? AnsiToWide(reinterpret_cast<const char*>(propBuf + desc->ProductIdOffset)) : L"";

        if (!vendor.empty() && !product.empty()) {
            info.friendlyName = vendor + L" " + product;
        } else if (!product.empty()) {
            info.friendlyName = product;
        } else {
            info.friendlyName = L"USB Disk " + std::to_wstring(info.diskNumber);
        }

        GET_LENGTH_INFORMATION lenInfo = {};
        if (DeviceIoControl(hDisk.h, IOCTL_DISK_GET_LENGTH_INFO,
                            nullptr, 0, &lenInfo, sizeof(lenInfo), &bytesRet, nullptr)) {
            info.sizeBytes = static_cast<uint64_t>(lenInfo.Length.QuadPart);
        } else {
            DISK_GEOMETRY_EX geom = {};
            if (DeviceIoControl(hDisk.h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX,
                                nullptr, 0, &geom, sizeof(geom), &bytesRet, nullptr)) {
                info.sizeBytes = static_cast<uint64_t>(geom.DiskSize.QuadPart);
            }
        }

        GET_DISK_ATTRIBUTES diskAttrs = {};
        if (DeviceIoControl(hDisk.h, IOCTL_DISK_GET_DISK_ATTRIBUTES,
                            nullptr, 0, &diskAttrs, sizeof(diskAttrs), &bytesRet, nullptr)) {
            info.isOffline = (diskAttrs.Attributes & DISK_ATTRIBUTE_OFFLINE) != 0;
        }

        auto it = volumesByDisk.find(info.diskNumber);
        if (it != volumesByDisk.end()) {
            info.volumes = it->second;
            std::sort(info.volumes.begin(), info.volumes.end(), [](const UsbVolumeInfo& a, const UsbVolumeInfo& b) {
                return a.driveLetter < b.driveLetter;
            });
            if (info.sizeBytes == 0) {
                for (const auto& v : info.volumes) {
                    info.sizeBytes += v.totalBytes;
                }
            }
        }

        disks.push_back(std::move(info));
    }

    SetupDiDestroyDeviceInfoList(hDevInfo);

    std::sort(disks.begin(), disks.end(), [](const UsbDiskInfo& a, const UsbDiskInfo& b) {
        return a.diskNumber < b.diskNumber;
    });
    return disks;
}
