//
// resource.h - resource IDs for raspinfo.exe (src\apps\raspinfo)
//
#ifndef __RASPINFO_RESOURCE_H
#define __RASPINFO_RESOURCE_H

#ifndef IDC_STATIC
#define IDC_STATIC      (-1)
#endif

#define IDI_RASPINFO    101             // application icon (first icon resource)

#define IDD_RASPINFO    200             // main dialog with the tab control
#define IDC_TAB         201
#define IDD_BOARD       202             // tab page "Board"
#define IDD_MEMORY      203             // tab page "Memory"

// Board page values
#define IDC_MODEL       301
#define IDC_SOC         302
#define IDC_CPU         303
#define IDC_FREQ        304
#define IDC_SERIAL      305
#define IDC_REVISION    306
#define IDC_MAC         307
#define IDC_FIRMWARE    308

// Memory page values
#define IDC_MEMTOTAL    401
#define IDC_MEMGPU      402
#define IDC_MEMCE       403
#define IDC_MEMUSABLE   404
#define IDC_MEMINUSE    405
#define IDC_MEMAVAIL    406
#define IDC_MEMLOAD     407
#define IDC_UPTIME      408

#endif
