#pragma once

#define IDR_MANIFEST            1
#define IDI_APPICON             101

// Custom window messages (worker -> UI)
#define WM_APP_DEVICES_LOADED   (WM_APP + 1)
#define WM_APP_EJECT_PROGRESS   (WM_APP + 2)
#define WM_APP_EJECT_DONE       (WM_APP + 3)
#define WM_APP_DIAG_DONE        (WM_APP + 4)
#define WM_APP_TIMER_TICK       (WM_APP + 5)

// Control IDs
#define IDC_LIST_DEVICES        1001
#define IDC_BTN_REFRESH         1002
#define IDC_BTN_EJECT           1003
#define IDC_BTN_CANCEL          1004
#define IDC_BTN_ADMIN           1005
#define IDC_PROGRESS_BAR        1006
#define IDC_LBL_STATUS          1007
#define IDC_EDIT_LOG            1008
#define IDC_LIST_BLOCKERS       1009
#define IDC_BTN_SCAN_BLOCKERS   1010

// Reason / resolution action buttons when eject is blocked
#define IDC_GRP_REASONS         1020
#define IDC_BTN_REASON_EXPLORER 1021
#define IDC_BTN_REASON_SERVICE  1022
#define IDC_BTN_REASON_KILL_APP 1023
#define IDC_BTN_REASON_DISMOUNT 1024
#define IDC_BTN_REASON_OFFLINE  1025
#define IDC_LBL_ADVICE          1026
#define IDC_LBL_DRIVES_HDR      1027
