# System information (raspinfo.exe, raspinfocpl.cpl)

A tabbed dialog about the board, and a Control Panel icon "Raspberry Pi Info" that starts it.
Status: built, not yet tested on hardware; every firmware tag below is unverified until a run
shows it.

## Using it

Catalog item "System information (raspinfo.exe, raspinfocpl.cpl)" (`BSP_RASPINFO=1`). It selects
Common Controls and Control Panel. `raspinfo.exe` and `raspinfocpl.cpl` go to `\Windows`; the
control panel lists every `\Windows\*.cpl`. The source is `src\apps\raspinfo` (exe) and
`src\apps\raspinfocpl` (applet, only `CreateProcess` of the exe). A second start brings the open
window to the front. The dialog uses the system font and can be dragged; OK/X in the title bar
close it.

Board tab: model, SoC, CPU core, current and maximum CPU frequency, serial number, revision code,
LAN MAC ("N/A" on boards without a built-in LAN port: the firmware reports a MAC for every board,
the Wi-Fi one on a Zero W, so the app decides from the revision code), firmware version.

Memory tab (refreshed every second): total board memory, GPU (VideoCore) share, system (ARM)
share, memory usable by CE, in use, available, load %, uptime.

A value the firmware did not answer shows "Unknown".

## How it works

- `IOCTL_HAL_MY_GET_BOARD_INFO` (`image_cfg.h`, handler `OALIoCtlHalGetBoardInfo` in `ioctl.c`)
  asks the firmware one property tag per field (`0x00000001` firmware build time, `0x00010001`
  model, `0x00010002` revision, `0x00010004` serial, `0x00010005` ARM memory, `0x00010006`
  VideoCore memory, `0x00030002`/`0x00030004` ARM clock current/maximum, `0x00010003` MAC) and
  returns a `RASPI_BOARD_INFO` with a valid bit per field. The existing
  `IOCTL_HAL_MY_MAILBOX_PROPERTY` only whitelists display tags.
- **A user mode `KernelIoControl` cannot reach our OEM IOCTLs**: the kernel sends it to the stock
  `oalioctl.dll`, which answers error 50 (`ERROR_NOT_SUPPORTED`) for codes it does not know. Only
  kernel mode code (the K-flag drivers) reaches `OEMIoControl`. So `raspinfo.exe` loads the kernel
  library `raspinfok.dll` (`src\apps\raspinfok`, `NK SHK`) with `LoadKernelLibrary` and calls its
  `IOControl` export through `KernelLibIoControl`; the DLL forwards to the IOCTL.
- Model and SoC come from the revision code. Old style (bit 23 clear): table of codes 0x02-0x15
  (all BCM2835). New style (bit 23 set): type bits 4-11, processor bits 12-15. Bit 24 (warranty)
  is masked. An unlisted code shows "Unknown board (revision 0x...)".
- CPU core: the OS's own `IOCTL_PROCESSOR_INFORMATION` answer.
- Firmware version: `vcgencmd version` through the 'GCMD' service of the VCHIQ driver (`VCQ1:`,
  same call as `src\apps\vdectest\vcmem.cpp`), without the Copyright line. Without the VCHIQ
  driver, or if the firmware does not answer, the firmware build time from tag `0x00000001` is
  shown instead.
- Memory: ARM + VideoCore sizes are the firmware's split (set by `gpu_mem`); "usable by CE" and
  "available" come from `GlobalMemoryStatus` (the kernel image is already subtracted).
- Uptime is `GetTickCount` (milliseconds since boot), so it wraps after 49.7 days.

## Traps

- An OAL change needs `src\oal` rebuilt (check `nk.map` for `OALIoCtlHalGetBoardInfo`). If the
  board data is not available the Model line shows "Unavailable (IOCTL error N)": 2 =
  `raspinfok.dll` missing from the image, 50 = the IOCTL is not in the OAL (or called from user
  mode directly).
- The tab control class must be registered (`InitCommonControlsEx`) before `DialogBox`, because
  the dialog template creates it. The tab styles are not available to the resource compiler.
- Exe and applet share the target name `raspinfo`, so their `.pdb`/`.map` files in the flat
  release directory overwrite each other.
