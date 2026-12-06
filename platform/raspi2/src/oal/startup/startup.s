;
; Copyright (c) Microsoft Corporation.  All rights reserved.
;
;
; Use of this sample source code is subject to the terms of the Microsoft
; license agreement under which you licensed this sample source code. If
; you did not accept the terms of the license agreement, you are not
; authorized to use this sample source code. For the terms of the license,
; please see the license agreement between you and Microsoft or, if applicable,
; see the LICENSE.RTF on your install media or the root of your tools installation.
; THE SAMPLE SOURCE CODE IS PROVIDED "AS IS", WITH NO WARRANTIES OR INDEMNITIES.
;
;
;------------------------------------------------------------------------------
;
;   File:  startup.s
;
;   Hardware startup routine for the raspi2 BSP: BCM2836 / BCM2837
;   (Raspberry Pi 2 and 3, Cortex-A7 / Cortex-A53 in AArch32, ARMv7).
;
;   The firmware loads kernel7.img at physical 0x8000 and jumps to it on
;   core 0 with the MMU and caches off; cores 1-3 wait in the firmware's ARM
;   stub. Current firmware enters in HYP mode. StartUp:
;     1. leaves HYP mode for SVC (the CE kernel runs in SVC),
;     2. makes sure the MMU and data cache are off,
;     3. invalidates the TLBs, I-cache and branch predictor, and cleans and
;        invalidates every data cache level by set/way (same algorithm as the
;        TI EVM 3530 BSP's startup.s and the ARM Architecture Reference
;        Manual example),
;     4. with STARTUP_UART (serial debug log images without KITL, see
;        sources) programs UART0 for 115200 8N1 assuming the firmware's 48 MHz
;        UART clock and prints "raspi2: StartUp in HYP" (or SVC) - the first
;        sign of life, before the kernel or OAL run,
;     5. jumps to KernelStart with the physical address of OEMAddressTable.
;
;   The image is linked at virtual 0x80008000 but runs here at physical
;   0x8000 with the MMU off, so only pc-relative addresses of labels are
;   used (literal pool constants are physical register addresses).
;
;   Instructions the assembler may not know (ARMv7 barriers, WFI, and the
;   virtualization extension's ERET / MSR ELR_hyp) are written as DCD with
;   their ARM encodings (cond = AL).
;
;------------------------------------------------------------------------------

    OPT 2                                       ; disable listing
    INCLUDE     kxarm.h
    INCLUDE     bcm2835.inc
    INCLUDE     image_cfg.inc
    OPT 1                                       ; reenable listing

    IF :LNOT: :DEF: STARTUP_UART
        GBLL    STARTUP_UART
STARTUP_UART    SETL    {FALSE}
    ENDIF

; ARMv7 encodings
INSTR_DSB_SY        EQU     0xF57FF04F
INSTR_ISB_SY        EQU     0xF57FF06F
INSTR_WFI           EQU     0xE320F003
INSTR_ERET          EQU     0xE160006E
INSTR_MSR_ELRHYP_R0 EQU     0xE12EF300          ; msr ELR_hyp, r0
INSTR_SEV           EQU     0xE320F004
INSTR_WFE           EQU     0xE320F002

; Multi-core boot block (RASPI_MP_BOOT in mp.c; keep the offsets in step)
MPB_SCTLR           EQU     0x00
MPB_TTBCR           EQU     0x04
MPB_TTBR0           EQU     0x08
MPB_TTBR1           EQU     0x0C
MPB_DACR            EQU     0x10
MPB_PRRR            EQU     0x14
MPB_NMRR            EQU     0x18
MPB_CPACR           EQU     0x1C
MPB_TEMP_TTBR0      EQU     0x20
MPB_CONTINUE        EQU     0x24                ; kernel's NKMpStart, 0 = park
MPB_STAGE           EQU     0x30                ; DWORD per core
MPB_ALIVE           EQU     0x40                ; DWORD per core

; Static map: VA 0x80000000 cached / 0xA0000000 uncached = physical 0
STATIC_CACHED_BASE  EQU     0x80000000
STATIC_UNCACHED_BASE EQU    0xA0000000

PSR_A_BIT           EQU     0x100               ; asynchronous abort mask

; UART0 at 115200 with a 48 MHz clock: 48e6 / (16 * 115200) = 26 + 3/64
EARLY_UART_IBRD     EQU     26
EARLY_UART_FBRD     EQU     3

;------------------------------------------------------------------------------
; PUTC: write one character to UART0 (STARTUP_UART images only).
; Uses r0-r2.
;------------------------------------------------------------------------------
    MACRO
    PUTC    $char
    mov     r0, #$char
    bl      EarlyPutc
    MEND

;------------------------------------------------------------------------------
; LEAVE_HYP: if the core runs in HYP mode, drop to SVC mode (IRQ, FIQ and
; asynchronous aborts masked) and continue at $done; otherwise just branch
; there. r8 = mode the core was in. Uses r0. Used by StartUp (core 0) and
; RaspiSecondaryStart (cores 1-3), which both arrive in HYP on current
; firmware.
;------------------------------------------------------------------------------
    MACRO
    LEAVE_HYP $done
        mrs     r0, cpsr
        and     r8, r0, #Mode_MASK
        cmp     r8, #Mode_HYP
        bne     $done

        ; Turn off HYP traps, as Linux arch/arm/kernel/hyp-stub.S does:
        ; HCR (no virtualization), HSTR (no CP15 traps), HCPTR (no FP/NEON
        ; or trace traps), and let PL1 use the physical counter and timer.
        mov     r0, #0
        mcr     p15, 4, r0, c1, c1, 0           ; HCR = 0
        mcr     p15, 4, r0, c1, c1, 3           ; HSTR = 0
        mrc     p15, 4, r0, c1, c1, 2           ; HCPTR
        bic     r0, r0, #0x00000C00             ; TCP10, TCP11 (FP/NEON)
        bic     r0, r0, #0x00100000             ; TTA (trace)
        bic     r0, r0, #0x80000000             ; TCPAC
        mcr     p15, 4, r0, c1, c1, 2
        mrc     p15, 4, r0, c14, c1, 0          ; CNTHCTL
        orr     r0, r0, #3                      ; PL1PCEN, PL1PCTEN
        mcr     p15, 4, r0, c14, c1, 0
        mov     r0, #0
        mcrr    p15, 4, r0, r0, c14             ; CNTVOFF = 0

        ; Return to $done in SVC mode, IRQ, FIQ and async aborts masked.
        ldr     r0, =(Mode_SVC :OR: I_Bit :OR: F_Bit :OR: PSR_A_BIT)
        msr     spsr_cxsf, r0
        add     r0, pc, #$done - (. + 8)
        DCD     INSTR_MSR_ELRHYP_R0             ; msr ELR_hyp, r0
        DCD     INSTR_ERET                      ; eret
    MEND

    IMPORT  KernelStart
    IMPORT  g_dwRaspiMpBootPA

    STARTUPTEXT

;------------------------------------------------------------------------------
;    StartUp Entry
;------------------------------------------------------------------------------

    LEAF_ENTRY    StartUp

        b        ResetHandler
        b        .                ; HandlerUndef    (0x00000004)
        b        .                ; HandlerSWI      (0x00000008)
        b        .                ; HandlerPabort   (0x0000000C)
        b        .                ; HandlerDabort   (0x00000010)
        b        .                ; HandlerReserved (0x00000014)
        b        .                ; HandlerIRQ      (0x00000018)
        b        .                ; HandlerFIQ      (0x0000001C)

ResetHandler

;------------------------------------------------------------------------------
; 1. Leave HYP mode. r8 = mode we were entered in (for the UART message).
;------------------------------------------------------------------------------

        LEAVE_HYP InSvc

InSvc
        msr     cpsr_c, #(Mode_SVC :OR: I_Bit :OR: F_Bit)

;------------------------------------------------------------------------------
; 2. MMU and data cache off (the firmware leaves them off; make sure).
;------------------------------------------------------------------------------

        mrc     p15, 0, r0, c1, c0, 0           ; SCTLR
        bic     r0, r0, #(R1_M :OR: R1_C)
        mcr     p15, 0, r0, c1, c0, 0
        DCD     INSTR_ISB_SY

;------------------------------------------------------------------------------
; 3. Invalidate TLBs, I-cache and branch predictor; clean and invalidate all
;    data cache levels by set/way.
;------------------------------------------------------------------------------

        mov     r0, #0
        mcr     p15, 0, r0, c8, c7, 0           ; TLBIALL
        mcr     p15, 0, r0, c7, c5, 0           ; ICIALLU
        mcr     p15, 0, r0, c7, c5, 6           ; BPIALL
        DCD     INSTR_DSB_SY

        mrc     p15, 1, r0, c0, c0, 1           ; CLIDR
        ands    r3, r0, #0x07000000             ; LoC
        mov     r3, r3, lsr #23                 ; LoC * 2
        beq     CacheDone

        mov     r10, #0                         ; cache level * 2
CacheLevel
        add     r2, r10, r10, lsr #1            ; level * 3
        mov     r1, r0, lsr r2                  ; cache type of this level
        and     r1, r1, #7
        cmp     r1, #2
        blt     CacheSkip                       ; none, or I-cache only

        mcr     p15, 2, r10, c0, c0, 0          ; CSSELR: select the level
        DCD     INSTR_ISB_SY                    ; sync the CCSIDR change
        mrc     p15, 1, r1, c0, c0, 0           ; CCSIDR
        and     r2, r1, #7                      ; log2(line length) - 4
        add     r2, r2, #4                      ; set index shift
        ldr     r4, =0x3FF
        ands    r4, r4, r1, lsr #3              ; ways - 1
        clz     r5, r4                          ; way index shift
        ldr     r7, =0x7FFF
        ands    r7, r7, r1, lsr #13             ; sets - 1

CacheSet
        mov     r9, r4                          ; way counter
CacheWay
        orr     r11, r10, r9, lsl r5            ; level | way
        orr     r11, r11, r7, lsl r2            ; | set
        mcr     p15, 0, r11, c7, c14, 2         ; DCCISW: clean and invalidate
        subs    r9, r9, #1
        bge     CacheWay
        subs    r7, r7, #1
        bge     CacheSet

CacheSkip
        add     r10, r10, #2
        cmp     r3, r10
        bgt     CacheLevel

CacheDone
        mov     r10, #0
        mcr     p15, 2, r10, c0, c0, 0          ; CSSELR back to level 1
        DCD     INSTR_DSB_SY
        DCD     INSTR_ISB_SY

;------------------------------------------------------------------------------
; 4. First sign of life on UART0 (STARTUP_UART images only).
;------------------------------------------------------------------------------

    IF STARTUP_UART
        bl      EarlyUartInit
        PUTC    0x0D
        PUTC    0x0A
        PUTC    'r'
        PUTC    'a'
        PUTC    's'
        PUTC    'p'
        PUTC    'i'
        PUTC    '2'
        PUTC    ':'
        PUTC    ' '
        PUTC    'S'
        PUTC    't'
        PUTC    'a'
        PUTC    'r'
        PUTC    't'
        PUTC    'U'
        PUTC    'p'
        PUTC    ' '
        PUTC    'i'
        PUTC    'n'
        PUTC    ' '
        cmp     r8, #Mode_HYP
        bne     NotHypMsg
        PUTC    'H'
        PUTC    'Y'
        PUTC    'P'
        b       ModeMsgDone
NotHypMsg
        cmp     r8, #Mode_SVC
        bne     OtherModeMsg
        PUTC    'S'
        PUTC    'V'
        PUTC    'C'
        b       ModeMsgDone
OtherModeMsg
        PUTC    '?'
ModeMsgDone
        PUTC    0x0D
        PUTC    0x0A
    ENDIF

;------------------------------------------------------------------------------
; 5. Jump to the kernel
;------------------------------------------------------------------------------

        add     r0, pc, #g_oalAddressTable - (. + 8)
        bl      KernelStart
        b       .                               ; should not get here

;------------------------------------
;    Include OemAddressTable here.
;------------------------------------
        INCLUDE    OEMAddrTable.inc

        ENTRY_END

    IF STARTUP_UART
;-----------------------------------------------------------------------
;    EarlyUartInit: GPIO14/15 to ALT0 (TXD0/RXD0), UART0 115200 8N1 at a
;    48 MHz UART clock. OALUartInit (uart.c) programs it again later from
;    the clock the firmware reports. Uses r0-r2.
;-----------------------------------------------------------------------

        LEAF_ENTRY EarlyUartInit

        ldr     r1, =UART0_PA_CR
        mov     r0, #0
        str     r0, [r1]                        ; UART off

        ldr     r1, =GPFSEL1_PA_REG             ; GPIO 10-19
        ldr     r0, [r1]
        bic     r0, r0, #0x0003F000             ; GPIO14, GPIO15 function
        orr     r0, r0, #0x00024000             ; ALT0 (4) for both
        str     r0, [r1]

        ldr     r1, =UART0_PA_ICR
        ldr     r0, =0x7FF
        str     r0, [r1]                        ; clear all interrupts
        ldr     r1, =UART0_PA_IBRD
        mov     r0, #EARLY_UART_IBRD
        str     r0, [r1]
        ldr     r1, =UART0_PA_BBRD
        mov     r0, #EARLY_UART_FBRD
        str     r0, [r1]
        ldr     r1, =UART0_PA_LCRH
        mov     r0, #(LCRH_WLEN_8BITS :OR: LCRH_FEN)
        str     r0, [r1]
        ldr     r1, =UART0_PA_CR
        ldr     r0, =(CR_RXE :OR: CR_TXE :OR: CR_UARTEN)
        str     r0, [r1]

        mov     pc, lr
        ENTRY_END

;-----------------------------------------------------------------------
;    EarlyPutc: r0 = character. Waits for room in the transmit FIFO.
;    Uses r0-r2.
;-----------------------------------------------------------------------

        LEAF_ENTRY EarlyPutc
EarlyPutcWait
        ldr     r1, =UART0_PA_FR
        ldr     r2, [r1]
        tst     r2, #FR_TXFF
        bne     EarlyPutcWait
        ldr     r1, =UART0_PA_DR
        str     r0, [r1]
        mov     pc, lr
        ENTRY_END
    ENDIF

;-----------------------------------------------------------------------
;    RaspiCpuWaitForInterrupt (called from OEMIdle)
;    Completes outstanding memory accesses, then halts the core until an
;    interrupt is pending (ARMv7 DSB + WFI).
;-----------------------------------------------------------------------

        LEAF_ENTRY RaspiCpuWaitForInterrupt
        DCD     INSTR_DSB_SY
        DCD     INSTR_WFI
        mov     pc, lr
        ENTRY_END

;-----------------------------------------------------------------------
;    RaspiReadMpidr (mp.c): returns CP15 MPIDR; bits 1:0 = core number.
;-----------------------------------------------------------------------

        LEAF_ENTRY RaspiReadMpidr
        mrc     p15, 0, r0, c0, c0, 5           ; MPIDR
        mov     pc, lr
        ENTRY_END

;-----------------------------------------------------------------------
;    RaspiMpSaveRegs(DWORD *p) (mp.c): stores this core's SCTLR, TTBCR,
;    TTBR0, TTBR1, DACR, PRRR, NMRR and CPACR at p[0..7] (the MPB_ layout).
;-----------------------------------------------------------------------

        LEAF_ENTRY RaspiMpSaveRegs
        mrc     p15, 0, r1, c1, c0, 0           ; SCTLR
        str     r1, [r0, #MPB_SCTLR]
        mrc     p15, 0, r1, c2, c0, 2           ; TTBCR
        str     r1, [r0, #MPB_TTBCR]
        mrc     p15, 0, r1, c2, c0, 0           ; TTBR0
        str     r1, [r0, #MPB_TTBR0]
        mrc     p15, 0, r1, c2, c0, 1           ; TTBR1
        str     r1, [r0, #MPB_TTBR1]
        mrc     p15, 0, r1, c3, c0, 0           ; DACR
        str     r1, [r0, #MPB_DACR]
        mrc     p15, 0, r1, c10, c2, 0          ; PRRR
        str     r1, [r0, #MPB_PRRR]
        mrc     p15, 0, r1, c10, c2, 1          ; NMRR
        str     r1, [r0, #MPB_NMRR]
        mrc     p15, 0, r1, c1, c0, 2           ; CPACR
        str     r1, [r0, #MPB_CPACR]
        mov     pc, lr
        ENTRY_END

;-----------------------------------------------------------------------
;    RaspiMpKick(volatile DWORD *pMailbox, DWORD dwEntryPA) (mp.c): writes
;    the entry address into a core's start mailbox, then DSB + SEV so the
;    firmware stub (waiting in WFE) sees it.
;-----------------------------------------------------------------------

        LEAF_ENTRY RaspiMpKick
        str     r1, [r0]
        DCD     INSTR_DSB_SY
        DCD     INSTR_SEV
        mov     pc, lr
        ENTRY_END

;-----------------------------------------------------------------------
;    RaspiSecondaryStart: entry of cores 1-3, at its PHYSICAL address
;    (mp.c writes it into the core's mailbox 3). The core arrives from the
;    firmware stub with the MMU and caches off, on current firmware in HYP.
;    Only pc-relative code here until the MMU is on.
;
;    1. leave HYP for SVC, interrupts masked; MMU and caches off,
;    2. invalidate this core's L1 data cache by set/way (level 1 only: the
;       L2 is shared and holds core 0's data), I-cache, branch predictor,
;       TLB,
;    3. load core 0's MMU registers from the boot block (physical address in
;       g_dwRaspiMpBootPA), with TTBR0 = the temporary table that maps the
;       megabyte holding this code at its physical address, and turn the MMU
;       on with core 0's SCTLR,
;    4. jump to RaspiSecondaryVirtual at its kernel virtual address.
;
;    Progress: MPB_STAGE[core] = 1 after step 1, 2 before the MMU goes on,
;    3 at the virtual address. mp.c reads it through the uncached view.
;    r4 = boot block, r5 = core number.
;-----------------------------------------------------------------------

        LEAF_ENTRY RaspiSecondaryStart

        LEAVE_HYP SecInSvc

SecInSvc
        msr     cpsr_c, #(Mode_SVC :OR: I_Bit :OR: F_Bit)

        mrc     p15, 0, r0, c1, c0, 0           ; SCTLR
        bic     r0, r0, #(R1_M :OR: R1_C)
        mcr     p15, 0, r0, c1, c0, 0
        DCD     INSTR_ISB_SY

        ; r4 = physical address of the boot block
        ldr     r4, =g_dwRaspiMpBootPA          ; virtual address of the variable
        sub     r4, r4, #STATIC_CACHED_BASE     ; its physical address
        ldr     r4, [r4]
        mrc     p15, 0, r5, c0, c0, 5           ; MPIDR
        and     r5, r5, #3                      ; core number

        mov     r0, #1
        add     r1, r4, #MPB_STAGE
        str     r0, [r1, r5, lsl #2]            ; stage 1: alive, in SVC

        ; Invalidate the L1 data cache by set/way (no clean: this core has
        ; not used its cache since reset).
        mov     r0, #0
        mcr     p15, 2, r0, c0, c0, 0           ; CSSELR = L1 data
        DCD     INSTR_ISB_SY
        mrc     p15, 1, r1, c0, c0, 0           ; CCSIDR
        and     r2, r1, #7
        add     r2, r2, #4                      ; set index shift
        ldr     r6, =0x3FF
        ands    r6, r6, r1, lsr #3              ; ways - 1
        clz     r7, r6                          ; way index shift
        ldr     r3, =0x7FFF
        ands    r3, r3, r1, lsr #13             ; sets - 1
SecSet
        mov     r9, r6
SecWay
        mov     r11, r9, lsl r7                 ; way (level 0)
        orr     r11, r11, r3, lsl r2            ; | set
        mcr     p15, 0, r11, c7, c6, 2          ; DCISW
        subs    r9, r9, #1
        bge     SecWay
        subs    r3, r3, #1
        bge     SecSet

        mov     r0, #0
        mcr     p15, 0, r0, c7, c5, 0           ; ICIALLU
        mcr     p15, 0, r0, c7, c5, 6           ; BPIALL
        mcr     p15, 0, r0, c8, c7, 0           ; TLBIALL
        DCD     INSTR_DSB_SY
        DCD     INSTR_ISB_SY

        ; Core 0's MMU setup, TTBR0 = temporary identity table.
        ldr     r0, [r4, #MPB_CPACR]
        mcr     p15, 0, r0, c1, c0, 2           ; CPACR (VFP/NEON access)
        ldr     r0, [r4, #MPB_DACR]
        mcr     p15, 0, r0, c3, c0, 0           ; DACR
        ldr     r0, [r4, #MPB_PRRR]
        mcr     p15, 0, r0, c10, c2, 0          ; PRRR
        ldr     r0, [r4, #MPB_NMRR]
        mcr     p15, 0, r0, c10, c2, 1          ; NMRR
        ldr     r0, [r4, #MPB_TTBCR]
        mcr     p15, 0, r0, c2, c0, 2           ; TTBCR
        ldr     r0, [r4, #MPB_TTBR1]
        mcr     p15, 0, r0, c2, c0, 1           ; TTBR1 (kernel)
        ldr     r0, [r4, #MPB_TEMP_TTBR0]
        mcr     p15, 0, r0, c2, c0, 0           ; TTBR0 (identity)
        mov     r0, #0
        mcr     p15, 0, r0, c13, c0, 1          ; CONTEXTIDR = 0 (ASID 0)
        mcr     p15, 0, r0, c8, c7, 0           ; TLBIALL
        DCD     INSTR_DSB_SY
        DCD     INSTR_ISB_SY

        mov     r0, #2
        add     r1, r4, #MPB_STAGE
        str     r0, [r1, r5, lsl #2]            ; stage 2: MMU going on

        ldr     r6, =RaspiSecondaryVirtual      ; virtual address
        ldr     r0, [r4, #MPB_SCTLR]
        mcr     p15, 0, r0, c1, c0, 0           ; SCTLR: MMU and caches on
        DCD     INSTR_ISB_SY
        mov     pc, r6                          ; to the kernel address

        ENTRY_END

;-----------------------------------------------------------------------
;    RaspiSecondaryVirtual: cores 1-3 continue here at the kernel virtual
;    address. r4 = physical address of the boot block, r5 = core number.
;    Switch TTBR0 to the kernel's table, report, and enter the kernel at
;    MPB_CONTINUE (NKMpStart: it waits there until the kernel releases the
;    cores, sets up its own stacks and calls OEMMpPerCPUInit). If mp.c has
;    cleared MPB_CONTINUE (the core reported too late), park in WFE.
;-----------------------------------------------------------------------

        LEAF_ENTRY RaspiSecondaryVirtual

        add     r4, r4, #STATIC_UNCACHED_BASE   ; uncached view of the block

        ldr     r0, [r4, #MPB_TTBR0]
        mcr     p15, 0, r0, c2, c0, 0           ; TTBR0 (kernel)
        mov     r0, #0
        mcr     p15, 0, r0, c8, c7, 0           ; TLBIALL
        DCD     INSTR_DSB_SY
        DCD     INSTR_ISB_SY

        mov     r0, #3
        add     r1, r4, #MPB_STAGE
        str     r0, [r1, r5, lsl #2]            ; stage 3: running virtual

        mrc     p15, 0, r0, c0, c0, 5           ; MPIDR
        add     r1, r4, #MPB_ALIVE
        str     r0, [r1, r5, lsl #2]            ; alive: MPIDR
        DCD     INSTR_DSB_SY

        ldr     r0, [r4, #MPB_CONTINUE]
        cmp     r0, #0
        beq     SecPark
        mov     r1, #4
        add     r2, r4, #MPB_STAGE
        str     r1, [r2, r5, lsl #2]            ; stage 4: entering the kernel
        DCD     INSTR_DSB_SY
        mov     pc, r0                          ; NKMpStart, interrupts masked

SecPark
        DCD     INSTR_WFE
        b       SecPark

        ENTRY_END

        LTORG

        END
