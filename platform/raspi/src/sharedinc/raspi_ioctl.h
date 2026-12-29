//
// raspi_ioctl.h
//
// BSP-specific IOCTLs and the structures shared between the OAL and the
// drivers and applications in platform\raspi. Common to every Raspberry Pi
// BSP; included by each BSP's image_cfg.h, which defines the board's
// memory map and bus addresses.
//
#ifndef __RASPI_IOCTL_H
#define __RASPI_IOCTL_H

#if __cplusplus
extern "C" {
#endif

// We use this to tell the UART ISR routine where our buffers are.
#define IOCTL_HAL_SET_KITL_SERIAL_BUFFERS   CTL_CODE(FILE_DEVICE_HAL, 2048+10, METHOD_BUFFERED, FILE_ANY_ACCESS)

// I use this to pass display configuration info to the display driver
#define IOCTL_HAL_MY_GET_HARDWARE_POINTERS   CTL_CODE(FILE_DEVICE_HAL, 2048+11, METHOD_BUFFERED, FILE_ANY_ACCESS)

// The SD host driver uses this to read the VideoCore EMMC base clock (in Hz),
// because the BCM2835 Arasan capabilities register reads 0. Output buffer is a
// single DWORD (the clock rate). Handler: OALIoCtlHalGetEmmcClock in ioctl.c.
#define IOCTL_HAL_MY_GET_EMMC_CLOCK          CTL_CODE(FILE_DEVICE_HAL, 2048+12, METHOD_BUFFERED, FILE_ANY_ACCESS)

// The USB Ethernet driver (smsc95xx) uses this to read the board MAC address
// the VideoCore firmware assigns (B8:27:EB plus the low serial-number bytes on
// a Pi 1, the same address Linux uses); the LAN951x on the Pi has no EEPROM.
// Output buffer is 6 bytes, in transmission order. Handler:
// OALIoCtlHalGetMacAddress in ioctl.c.
#define IOCTL_HAL_MY_GET_MAC_ADDRESS         CTL_CODE(FILE_DEVICE_HAL, 2048+13, METHOD_BUFFERED, FILE_ANY_ACCESS)

// Sends a list of VideoCore property tags in one mailbox message (the display
// driver uses it for the frame buffer and the hardware cursor). Input: the
// tags back to back, each [tag id][value buffer size in bytes][0][values...],
// without the message header or end tag. Output (may be the same buffer, at
// least as large): the same tags as the VideoCore answered them. Only frame
// buffer (0x0004xxxx), cursor (0x00008010, 0x00008011), "get DMA channels"
// (0x00060001), "get clock rate" (0x00030002), "set SDHOST clock" (0x00038042)
// and "set GPIO state" (0x00038041) tags are accepted,
// at most RASPI_MAILBOX_MAX_TAG_BYTES. The IOCTL fails if the message as a
// whole is rejected; the caller checks each tag's response bit (0x80000000 in
// the third word) and values. Handler: OALIoCtlHalMailboxProperty in ioctl.c.
#define IOCTL_HAL_MY_MAILBOX_PROPERTY        CTL_CODE(FILE_DEVICE_HAL, 2048+14, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define RASPI_MAILBOX_MAX_TAG_BYTES          1024

// Asynchronous property message, so the caller does not busy-wait for the
// VideoCore (a cursor move takes ~2.2 ms). Input: RASPI_MAILBOX_ASYNC.
//  SEND:    pvMessage is a complete property message (size, request code 0,
//           tags with the same rules as IOCTL_HAL_MY_MAILBOX_PROPERTY, end
//           tag) in the caller's physically contiguous memory, already in
//           RAM (uncached, write buffer drained); dwBusAddr is its VideoCore
//           bus address (16-byte aligned). The OAL checks it, posts it and
//           returns at once. Fails if a message is already pending.
//  POLL:    output DWORD: 1 = the VideoCore has answered (the reply is in
//           the caller's buffer and the request is finished), 0 = not yet.
//  ABANDON: forget the pending message (after a timeout; a late reply is
//           then discarded).
// Only one asynchronous message can be pending. Handler:
// OALIoCtlHalMailboxAsync in ioctl.c.
#define IOCTL_HAL_MY_MAILBOX_ASYNC           CTL_CODE(FILE_DEVICE_HAL, 2048+15, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define RASPI_MAILBOX_ASYNC_SEND             1
#define RASPI_MAILBOX_ASYNC_POLL             2
#define RASPI_MAILBOX_ASYNC_ABANDON          3

typedef struct {
	DWORD dwCommand;        // RASPI_MAILBOX_ASYNC_xxx
	DWORD dwBusAddr;        // SEND: bus address of the message
	VOID *pvMessage;        // SEND: kernel virtual address of the message
	DWORD cbMessage;        // SEND: message size in bytes (= its first word)
} RASPI_MAILBOX_ASYNC;

// raspinfo.exe uses this to read the board identity from the VideoCore
// firmware (property tags: firmware version, board model and revision,
// serial, ARM and VideoCore memory, ARM clock, MAC). Output: one
// RASPI_BOARD_INFO. Each field is only meaningful if its RASPI_BI_xxx bit is set
// in dwValid (the firmware did not answer that tag otherwise). Handler:
// OALIoCtlHalGetBoardInfo in ioctl.c. Only kernel mode callers reach it (a
// user mode KernelIoControl goes to the stock oalioctl.dll, which answers
// ERROR_NOT_SUPPORTED for it): raspinfo.exe loads the kernel library
// raspinfok.dll (src\apps\raspinfok) and calls IOCTL_RASPINFOK_GET_BOARD_INFO
// on it with KernelLibIoControl; the DLL forwards to this IOCTL.
#define RASPINFOK_DLL                        L"raspinfok.dll"
#define IOCTL_RASPINFOK_GET_BOARD_INFO       1
#define IOCTL_HAL_MY_GET_BOARD_INFO         CTL_CODE(FILE_DEVICE_HAL, 2048+16, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define RASPI_BI_FWVERSION    0x00000001
#define RASPI_BI_MODEL        0x00000002
#define RASPI_BI_REVISION     0x00000004
#define RASPI_BI_SERIAL       0x00000008
#define RASPI_BI_ARMMEM       0x00000010
#define RASPI_BI_VCMEM        0x00000020
#define RASPI_BI_ARMCLOCK     0x00000040
#define RASPI_BI_ARMMAXCLOCK  0x00000080
#define RASPI_BI_MAC          0x00000100

typedef struct {
	DWORD dwValid;          // RASPI_BI_xxx bits of the fields that were read
	DWORD dwFwVersion;      // firmware build time (seconds since 1970)
	DWORD dwBoardModel;     // legacy board model (often 0)
	DWORD dwBoardRevision;  // board revision code
	DWORD dwSerialLow;      // board serial number, low word
	DWORD dwSerialHigh;     // board serial number, high word
	DWORD dwArmBase;        // memory given to the ARM (CE): base, size in bytes
	DWORD dwArmSize;
	DWORD dwVcBase;         // memory given to the VideoCore (GPU): base, size
	DWORD dwVcSize;
	DWORD dwArmClockHz;     // current and maximum ARM clock
	DWORD dwArmMaxClockHz;
	BYTE  abMac[8];         // MAC address in transmission order (6 bytes used)
} RASPI_BOARD_INFO;

// Consumer IR receiver capture for cir.dll (src\drivers\cir). The OAL
// timestamps every edge of the receiver output in OEMInterruptHandler (GPIO
// bank 0 interrupt, GPU IRQ 49, raised as SYSINTR_CIR) and keeps the edges in
// a ring; the driver sets the pin up and reads the edges with this IOCTL.
// Input: RASPI_CIR_REQ.
//  START: dwPin (GPIO 0..31, not 16, the status LED; not 14/15
//         when UART0 is KITL or COM1, nor 17 (RTS) then with BSP_UART_RTS)
//         becomes an input with pull-up, edge detection on both edges; the
//         ring and the overrun count are cleared.
//  STOP:  edge detection off.
//  READ:  output RASPI_CIR_EDGES: the edges taken out of the ring (as many
//         as fit in the output buffer), dwNow = system timer at the read,
//         dwOverruns = edges dropped since START (ring full).
// Times are the 1 MHz system timer (CLO, wraps every ~71 minutes). Handler:
// OALIoCtlHalCir in cir.c. Kernel mode callers only.
#define IOCTL_HAL_MY_CIR                    CTL_CODE(FILE_DEVICE_HAL, 2048+17, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define RASPI_CIR_START                     1
#define RASPI_CIR_STOP                      2
#define RASPI_CIR_READ                      3

typedef struct {
	DWORD dwCommand;        // RASPI_CIR_xxx
	DWORD dwPin;            // START: GPIO number
} RASPI_CIR_REQ;

typedef struct {
	DWORD dwTime;           // system timer (us) when the ISR saw the edge
	DWORD dwLevel;          // pin level read just after it: 0 = low (on a
	                        // TSOP-type receiver: IR carrier present)
} RASPI_CIR_EDGE;

typedef struct {
	DWORD dwNow;            // system timer (us) at the read
	DWORD dwOverruns;       // edges dropped since START
	DWORD nEdges;           // edges in aEdges
	RASPI_CIR_EDGE aEdges[1];
} RASPI_CIR_EDGES;

#define RASPI_CIR_EDGES_HDR                 (3 * sizeof(DWORD))

// IOCTL_HAL_MY_GET_PC_SAMPLES (diagnostic, kernel mode callers only): the OAL's
// 1 ms tick ISR records the interrupted PC and the current thread ID in a
// ring of RASPI_PC_SAMPLE_RING entries. Output: RASPI_PC_SAMPLES with the
// newest samples that fit in the buffer, oldest first; dwCount = samples taken
// since boot (free running). No input. Handler: OALIoCtlHalGetPcSamples in
// pcsample.c.
#define IOCTL_HAL_MY_GET_PC_SAMPLES         CTL_CODE(FILE_DEVICE_HAL, 2048+18, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define RASPI_PC_SAMPLE_RING                1024

typedef struct {
	DWORD dwPc;             // return address of the interrupted code
	DWORD dwThreadId;       // current thread when the tick came
} RASPI_PC_SAMPLE;

typedef struct {
	DWORD dwCount;          // samples taken since boot
	DWORD nSamples;         // samples in aSamples
	RASPI_PC_SAMPLE aSamples[1];
} RASPI_PC_SAMPLES;

#define RASPI_PC_SAMPLES_HDR                (2 * sizeof(DWORD))

// IOCTL_HAL_MY_USBISOCH (kernel mode callers only): dwchci attaches to the OAL's
// USB interrupt service routine (usbisoch.h). Input: DWORD, 1 = attach, 0 =
// detach. Output of attach: pointer to the OAL's RASPI_USBISOCH. Call it while
// the USB interrupt is disabled. Handler: OALIoCtlHalUsbIsoch in usbisoch.c.
#define IOCTL_HAL_MY_USBISOCH               CTL_CODE(FILE_DEVICE_HAL, 2048+20, METHOD_BUFFERED, FILE_ANY_ACCESS)

// IOCTL_HAL_MY_GET_DISPLAY_ROTATION (kernel mode callers only): how config.txt
// turns the picture, for the touch drivers (raspi_rotate.h). Output: one
// RASPI_DISPLAY_ROTATION. Handler: OALIoCtlHalGetDisplayRotation in disprot.c.
#define IOCTL_HAL_MY_GET_DISPLAY_ROTATION   CTL_CODE(FILE_DEVICE_HAL, 2048+21, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define RASPI_DISPLAY_LCD                   0       // DSI display
#define RASPI_DISPLAY_HDMI                  2
#define RASPI_DISPLAY_UNKNOWN               0xFFFFFFFF

typedef struct {
	DWORD dwDisplay;        // RASPI_DISPLAY_xxx (the firmware's display id)
	DWORD dwRotation;       // display_lcd_rotate or display_hdmi_rotate:
	                        // clockwise, in steps of 90 degrees (0..3)
	DWORD dwPanelRotation;  // lcd_rotate (the panel's own scan direction)
} RASPI_DISPLAY_ROTATION;

// IOCTL_HAL_MY_STATUS_LED (kernel mode callers only): the board's status
// (ACT) LED, which the OAL picks from the firmware board revision (led.c).
// Input RASPI_STATUS_LED_REQ.
//  GET_INFO: output DWORD RASPI_LED_xxx. NONE: no LED known for this board;
//            GPIO: the 1 ms tick ISR blinks it, nothing to do; FIRMWARE: on
//            the firmware's GPIO expander (Pi 3 Model B), which the ISR cannot
//            reach: a thread blinks it with SET (src\drivers\statusled).
//  SET:      dwOn 1 = lit, 0 = dark (the OAL handles the polarity).
#define IOCTL_HAL_MY_STATUS_LED             CTL_CODE(FILE_DEVICE_HAL, 2048+19, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define RASPI_STATUS_LED_GET_INFO           1
#define RASPI_STATUS_LED_SET                2

#define RASPI_LED_NONE                      0
#define RASPI_LED_GPIO                      1
#define RASPI_LED_FIRMWARE                  2

typedef struct {
	DWORD dwCommand;        // RASPI_STATUS_LED_xxx
	DWORD dwOn;             // SET: 1 lit, 0 dark
} RASPI_STATUS_LED_REQ;

// Structure used by the interrupt code to manage the serial FIFO buffers
typedef struct {
	PBYTE pRecvBuff;
	DWORD dwRecvLen;
	volatile DWORD dwRecvHead;
	volatile DWORD dwRecvTail;
	PBYTE pTransBuff;
	DWORD dwTransLen;
	volatile DWORD dwTransHead;
	volatile DWORD dwTransTail;
} KITLSERIALBUFFSTRUCT, *PKITLSERIALBUFFSTRUCT;

// Structure used to pass the display information up to the video driver.
typedef struct {
	int nWidth;
	int nHeight;
	int nBitsPerPixel;
	DWORD dwColorMaskRed;
	DWORD dwColorMaskGreen;
	DWORD dwColorMaskBlue;
	DWORD dwColorMaskAlpha;
	DWORD dwStride;
	DWORD dwPhysFrameBuffer;
	PBYTE pFrameBuffer;
	DWORD dwFBSize;
} MYDISPLAYSETTTNGS, *PMYDISPLAYSETTTNGS;

// Structure that is used to return the low level memory mapping with the IOCTL
// IOCTL_HAL_MY_GET_HARDWARE_POINTERS. This avoids each driver from having to
// do do the phys to vert mapping individually.
typedef struct {
	DWORD dwPhysSOCRegs;
	PBYTE pSOCRegs;
	DWORD dwPhysFrameBuffer;
	PBYTE pFrameBuffer;
} MYHARDWAREPTRSTRUCT, *PMYHARDWAREPTRSTRUCT;

#if __cplusplus
}
#endif

#endif
