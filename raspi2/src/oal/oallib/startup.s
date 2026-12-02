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
;   Hardware startup routine for Raspberry Pi
;
;------------------------------------------------------------------------------

    OPT 2                                       ; disable listing
    INCLUDE     kxarm.h
    INCLUDE     bcm2835.inc
    INCLUDE     image_cfg.inc
    OPT 1                                       ; reenable listing

;------------------------------------------------------------------------------
;    Macro For VFP
;------------------------------------------------------------------------------
VFPEnable                           EQU        (0x40000000)

	IMPORT		KernelStart

    STARTUPTEXT

;------------------------------------------------------------------------------
;------------------------------------------------------------------------------
;    StartUp Entry
;
;    Main entry point for CPU initialization.
;------------------------------------------------------------------------------
;------------------------------------------------------------------------------

    LEAF_ENTRY    StartUp

        b        ResetHandler
        b        .                ; HandlerUndef    (0x00000004)
        b        .                ; HandlerSWI        (0x00000008)
        b        .                ; HandlerPabort    (0x0000000C)
        b        .                ; HandlerDabort    (0x00000010)
        b        .                ; HandlerReserved    (0x00000014)
        b        .                ; HandlerIRQ        (0x00000018)
        b        .                ; HandlerFIQ        (0x0000001C)

;------------------------------------------------------------------------------
;    ResetHandler Function
;
;    Reset Exception Handler
;------------------------------------------------------------------------------

ResetHandler
	ldr     sp, =0x1000						; IRQStack
	
;------------------------------
;    Enable Instruction Cache
;------------------------------

;	mov        r0, #0
;	mcr        p15, 0, r0, c7, c7, 0		; Invalidate Entire I&D Cache

;	mrc        p15, 0, r0, c1, c0, 0		; Enable I Cache
;	orr        r0, r0, #R1_I
;	mcr        p15, 0, r0, c1, c0, 0

;------------------------------------
; Enable VFP via Coprocessor Access Cotrol Register
;------------------------------------
;       mrc        p15, 0, r0, c1, c0, 2
;        orr        r0, r0, #0x00F00000
;        mcr        p15, 0, r0, c1, c0, 2
;------------------------------------
; Add following: SISO added
; Enable FPEXC enable bit to enable VFP
;------------------------------------
;        MOV        r1, #0
;        MCR        p15, 0, r1, c7, c5, 4
;        MOV        r0,#VFPEnable
;        FMXR       FPEXC, r0       ; FPEXC = r0
;        nop
        nop
        nop
        nop
        nop


;------------------------------
; Setup GPIOs for use.  
;
; Current use:
;
;   GPIO 16 == Output	(OK LED)
;
; UART0 (GPIO 14/15, RTS on 17) is set up in C by OALUartInit (uart.c),
; called from OEMInitDebugSerial: its divisors depend on the UART clock
; the firmware reports.
;
;------------------------------

;
; Select Reg 0 controls GPIOs 0-9
; This was to set GPIO 6 to ensure that the LAN/USB hub chip was enabled.
; Looks like the init code already does this.
;

	ldr		r0, =GPFSEL0_PA_REG		; GPIO Select reg 1
	ldr		r1,[r0]					; Read reg

	ldr		r2, =(SETASMASK<<GPIO06_R0_SHFT)
	ldr		r3, =(SETASOUTPUT<<GPIO06_R0_SHFT)

	bic		r1, r1, r2				; clear out the old assignments
	orr		r1, r1, r3				; Set new GPIO assignments
	str		r1,[r0]					; Write reg

; Now set GPIO 6 (Lan 
	ldr		r0, =GPSET0_OFFSET		; GPIO Set reg 0
	ldr		r1, =(1<<6)             ; Set GPIO 6
	str		r1,[r0]					; Write reg


;
; Select Reg 1 controls GPIOs 10-19
;
	ldr		r0, =GPFSEL1_PA_REG		; GPIO Select reg 1
	ldr		r1,[r0]					; Read reg

	ldr		r2, =(SETASMASK<<GPIO16_R1_SHFT)
	ldr		r3, =(SETASOUTPUT<<GPIO16_R1_SHFT)

	bic		r1, r1, r2				; clear out the old assignments
	orr		r1, r1, r3				; Set new GPIO assignments
	str		r1,[r0]					; Write reg

;------------------------------
; Write something.  This code is kept in to help debug startup problems.  It needs to be
; commented out to enable KITL over serial. The UART is not programmed yet at this
; point (OALUartInit, uart.c), so it only works if the firmware left UART0 at 115200.
;------------------------------
	
;	ldr		r0, =0x0d
;	bl		QuickDebugOut
;	ldr		r0, =0x0a
;	bl		QuickDebugOut
;	ldr		r0, ='R'			
;	bl		QuickDebugOut
;	ldr		r0, ='A'			
;	bl		QuickDebugOut
;	ldr		r0, ='S'
;	bl		QuickDebugOut
;	ldr		r0, ='P'
;	bl		QuickDebugOut
;	ldr		r0, ='I'
;	bl		QuickDebugOut
;	ldr		r0, =0x0d
;	bl		QuickDebugOut
;	ldr		r0, =0x0a
;	bl		QuickDebugOut

	bl		SetOKLED

;------------------------------------
;    Jump to the kernel
;------------------------------------

	add     r0, pc, #g_oalAddressTable - (. + 8)
	bl      KernelStart
	b         .            ; Should not be here...
;------------------------------------
;    Include OemAddressTable here.
;------------------------------------
        INCLUDE    OEMAddrTable.inc        


        ENTRY_END
;-----------------------------------------------------------------------
;    End of StartUp
;-----------------------------------------------------------------------

;-----------------------------------------------------------------------
;    SetOKLED
;-----------------------------------------------------------------------

	LEAF_ENTRY SetOKLED

	ldr		r0, =GPCLR0_PA_REG		; GPIO Set reg 0 (bits 0-31)
	ldr		r1, =GPIO16_R0_BIT		; Get GPIO16 bit
	str		r1,[r0]					; Clear GPIO16
        
	mov     pc, lr					; return
	ENTRY_END

;-----------------------------------------------------------------------
;    QuickDebugOut
; R0 = char to write
;-----------------------------------------------------------------------

	LEAF_ENTRY QuickDebugOut
QuickDebugOut_1
	ldr		r1, =UART0_PA_FR		; UART0 flag register
	ldr		r2,[r1]
	tst		r2, #FR_TXFF
	bne		QuickDebugOut_1

	ldr		r1, =UART0_PA_DR		; UART0 data register
	str		r0,[r1]					; Set Reg
        
	mov     pc, lr					; return
	ENTRY_END

;-----------------------------------------------------------------------
;    RaspiCpuWaitForInterrupt (called from OEMIdle)
; Drain the write buffer, then halt the core until an interrupt is
; pending. ARMv6 CP15 forms (ARM1176 has no WFI/DSB instructions in
; this assembler): c7,c10,4 = data synchronization barrier,
; c7,c0,4 = wait for interrupt. Same sequence as Linux cpu_v6_do_idle.
;-----------------------------------------------------------------------

	LEAF_ENTRY RaspiCpuWaitForInterrupt
	mov		r0, #0
	mcr		p15, 0, r0, c7, c10, 4	; drain write buffer
	mcr		p15, 0, r0, c7, c0, 4	; wait for interrupt
	mov     pc, lr					; return
	ENTRY_END


        END

