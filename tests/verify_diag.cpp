#include "../src/usb_discovery.h"
#include "../src/blocker_diag.h"
#include <atomic>
#include <chrono>
#include <iostream>

int main() {
    auto disks = EnumerateUsbDisks();
    std::wcout << L"Found " << disks.size() << L" USB disk(s):\n";
    for (const auto& d : disks) {
        std::wcout << L"  Disk " << d.diskNumber << L": " << d.friendlyName
                   << L" | " << d.FormatSize()
                   << L" | " << d.mediaTypeDesc
                   << L" | Drives: " << d.FormatDriveLetters()
                   << L" | EjectID: " << d.ejectInstanceId << L"\n";
        for (const auto& v : d.volumes) {
            std::wcout << L"    Vol: " << v.driveLetter << L" (" << v.label << L", " << v.fileSystem
                       << L") NT=" << v.ntDeviceName << L"\n";
        }

        std::atomic_bool cancel{false};
        auto t0 = std::chrono::steady_clock::now();
        auto rep = DiagnoseDiskBlockers(d, 5000, cancel);
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        std::wcout << L"  Diag (" << ms << L" ms, timedOut=" << rep.timedOut
                   << L", pagefile=" << rep.hasPagefile << L"): " << rep.blockers.size() << L" blocker(s)\n";
        for (const auto& b : rep.blockers) {
            std::wcout << L"    - " << b.processName << L" (PID " << b.pid << L"): " << b.openPath << L"\n";
        }
        std::wcout << L"  Advice: " << rep.adviceSummary << L"\n";
    }
    return 0;
}
