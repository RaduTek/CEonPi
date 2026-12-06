;
; cache.s - ARMv7 cache and TLB maintenance for the raspi2 OAL, CEonPi
;
; Cortex-A7 (BCM2836) and Cortex-A53 in AArch32 (BCM2837). The low-level
; CP15 operations behind OEMCacheRangeFlush (flush.c); the geometry is read
; from CLIDR/CCSIDR in C (OALCacheGlobalsInit).
;
; - Whole data cache: clean (DCCSW) or clean+invalidate (DCCISW) by set/way,
;   every data or unified level up to the Level of Coherency (L1 and L2).
; - Data lines: by MVA to the Point of Coherency (DCCMVAC, DCCIMVAC), which
;   covers L1 and L2. The line step is CTR.DminLine (smallest line).
; - Instruction cache: ICIALLU / ICIMVAU plus BPIALL.
; - TLB: unified operations (A7 and A53 have no separate I/D main TLB).
;   One page: TLBIMVAA (all ASIDs, Multiprocessing Extensions, present on
;   A7 and A53), so the caller needs no ASID.
; - Local (non-shareable) operations: only core 0 runs.
;
; DSB/ISB are DCD encodings (the ARMv7 forms; the CP15 barriers depend on
; SCTLR.CP15BEN), as in startup.s.
;

        INCLUDE kxarm.h
        INCLUDE armmacros.s

INSTR_DSB_SY    EQU     0xF57FF04F
INSTR_ISB_SY    EQU     0xF57FF06F

        TEXTAREA

;-------------------------------------------------------------------------------
; Whole data cache by set/way. $crm: c10 = DCCSW (clean), c14 = DCCISW
; (clean and invalidate). $maxlvl2: at most this many levels * 2 (14 = all
; levels up to the Level of Coherency, 2 = L1 only). Uses r0-r11.
;
        MACRO
        DCACHE_SETWAY $crm, $maxlvl2

        mrc     p15, 1, r0, c0, c0, 1           ; CLIDR
        ands    r3, r0, #0x07000000             ; LoC
        mov     r3, r3, lsr #23                 ; LoC * 2
        beq     %f90
        cmp     r3, #$maxlvl2
        movgt   r3, #$maxlvl2

        mov     r10, #0                         ; cache level * 2
10
        add     r2, r10, r10, lsr #1            ; level * 3
        mov     r1, r0, lsr r2                  ; cache type of this level
        and     r1, r1, #7
        cmp     r1, #2
        blt     %f40                            ; none, or I-cache only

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
20
        mov     r9, r4                          ; way counter
30
        orr     r11, r10, r9, lsl r5            ; level | way
        orr     r11, r11, r7, lsl r2            ; | set
        mcr     p15, 0, r11, c7, $crm, 2        ; DCCSW / DCCISW
        subs    r9, r9, #1
        bge     %b30
        subs    r7, r7, #1
        bge     %b20
40
        add     r10, r10, #2
        cmp     r3, r10
        bgt     %b10
90
        mov     r10, #0
        mcr     p15, 2, r10, c0, c0, 0          ; CSSELR back to level 1
        DCD     INSTR_DSB_SY
        DCD     INSTR_ISB_SY
        MEND

;-------------------------------------------------------------------------------
; Data lines by MVA. r0 = address, r1 = size in bytes. $crm: c10 = DCCMVAC
; (clean), c14 = DCCIMVAC (clean and invalidate). Uses r0-r3.
;
        MACRO
        DCACHE_LINES $crm

        add     r1, r0, r1                      ; end
        mrc     p15, 0, r2, c0, c0, 1           ; CTR
        mov     r2, r2, lsr #16
        and     r2, r2, #0xF                    ; DminLine: log2(words)
        mov     r3, #4
        mov     r2, r3, lsl r2                  ; line size in bytes
        sub     r3, r2, #1
        bic     r0, r0, r3                      ; align down
10
        mcr     p15, 0, r0, c7, $crm, 1         ; DCCMVAC / DCCIMVAC
        add     r0, r0, r2
        cmp     r0, r1
        blo     %b10
        DCD     INSTR_DSB_SY
        MEND

;-------------------------------------------------------------------------------
; VOID OALCleanDCache(void) - write back the whole data cache (all levels)
;
        LEAF_ENTRY OALCleanDCache
        stmfd   sp!, {r4-r11, lr}
        DCACHE_SETWAY c10, 14
        ldmfd   sp!, {r4-r11, lr}
        RETURN

;-------------------------------------------------------------------------------
; VOID OALFlushDCache(void) - write back and invalidate the whole data cache
;
        LEAF_ENTRY OALFlushDCache
        stmfd   sp!, {r4-r11, lr}
        DCACHE_SETWAY c14, 14
        ldmfd   sp!, {r4-r11, lr}
        RETURN

;-------------------------------------------------------------------------------
; VOID OALCleanDCacheL1(void) - write back this core's L1 data cache only
; (multi-core: the other cores' part of a whole-cache clean; the L2 is shared
; and the requesting core cleans it afterwards)
;
        LEAF_ENTRY OALCleanDCacheL1
        stmfd   sp!, {r4-r11, lr}
        DCACHE_SETWAY c10, 2
        ldmfd   sp!, {r4-r11, lr}
        RETURN

;-------------------------------------------------------------------------------
; VOID OALFlushDCacheL1(void) - write back and invalidate this core's L1 data
; cache only (see OALCleanDCacheL1)
;
        LEAF_ENTRY OALFlushDCacheL1
        stmfd   sp!, {r4-r11, lr}
        DCACHE_SETWAY c14, 2
        ldmfd   sp!, {r4-r11, lr}
        RETURN

;-------------------------------------------------------------------------------
; VOID OALCleanDCacheLines(VOID *pAddress, UINT32 size)
;
        LEAF_ENTRY OALCleanDCacheLines
        cmp     r1, #0
        beq     %f99
        DCACHE_LINES c10
99
        RETURN

;-------------------------------------------------------------------------------
; VOID OALFlushDCacheLines(VOID *pAddress, UINT32 size)
;
        LEAF_ENTRY OALFlushDCacheLines
        cmp     r1, #0
        beq     %f99
        DCACHE_LINES c14
99
        RETURN

;-------------------------------------------------------------------------------
; VOID OALFlushICache(void) - invalidate the instruction cache and the branch
; predictor
;
        LEAF_ENTRY OALFlushICache
        mov     r0, #0
        mcr     p15, 0, r0, c7, c5, 0           ; ICIALLU
        mcr     p15, 0, r0, c7, c5, 6           ; BPIALL
        DCD     INSTR_DSB_SY
        DCD     INSTR_ISB_SY
        RETURN

;-------------------------------------------------------------------------------
; VOID OALFlushICacheLines(VOID *pAddress, UINT32 size)
;
        LEAF_ENTRY OALFlushICacheLines
        cmp     r1, #0
        beq     %f99
        add     r1, r0, r1                      ; end
        mrc     p15, 0, r2, c0, c0, 1           ; CTR
        and     r2, r2, #0xF                    ; IminLine: log2(words)
        mov     r3, #4
        mov     r2, r3, lsl r2                  ; line size in bytes
        sub     r3, r2, #1
        bic     r0, r0, r3                      ; align down
10
        mcr     p15, 0, r0, c7, c5, 1           ; ICIMVAU
        add     r0, r0, r2
        cmp     r0, r1
        blo     %b10
        mov     r0, #0
        mcr     p15, 0, r0, c7, c5, 6           ; BPIALL
        DCD     INSTR_DSB_SY
        DCD     INSTR_ISB_SY
99
        RETURN

;-------------------------------------------------------------------------------
; VOID OALClearTLB(void) - invalidate the whole (unified) TLB
;
        LEAF_ENTRY OALClearTLB
        mov     r0, #0
        DCD     INSTR_DSB_SY                    ; page table writes done
        mcr     p15, 0, r0, c8, c7, 0           ; TLBIALL
        mcr     p15, 0, r0, c7, c5, 6           ; BPIALL
        DCD     INSTR_DSB_SY
        DCD     INSTR_ISB_SY
        RETURN

;-------------------------------------------------------------------------------
; VOID OALClearTLBEntry(VOID *pAddress) - invalidate one page, any ASID
;
        LEAF_ENTRY OALClearTLBEntry
        mov     r0, r0, lsr #12
        mov     r0, r0, lsl #12                 ; page address, ASID field 0
        DCD     INSTR_DSB_SY                    ; page table writes done
        mcr     p15, 0, r0, c8, c7, 3           ; TLBIMVAA
        mov     r0, #0
        mcr     p15, 0, r0, c7, c5, 6           ; BPIALL
        DCD     INSTR_DSB_SY
        DCD     INSTR_ISB_SY
        RETURN

;-------------------------------------------------------------------------------
; Geometry registers, read by OALCacheGlobalsInit (flush.c)
;
; UINT32 OALCacheReadCLIDR(void)
        LEAF_ENTRY OALCacheReadCLIDR
        mrc     p15, 1, r0, c0, c0, 1           ; CLIDR
        RETURN

; UINT32 OALCacheReadCCSIDR(UINT32 csselr): csselr = (level - 1) << 1 | InD
        LEAF_ENTRY OALCacheReadCCSIDR
        mcr     p15, 2, r0, c0, c0, 0           ; CSSELR
        DCD     INSTR_ISB_SY
        mrc     p15, 1, r0, c0, c0, 0           ; CCSIDR
        mov     r1, #0
        mcr     p15, 2, r1, c0, c0, 0           ; CSSELR back to L1 data
        RETURN

;-------------------------------------------------------------------------------
; VOID OALInstructionBarrier(void) - ISB (OEMPTEUpdateBarrier, flush.c)
;
        LEAF_ENTRY OALInstructionBarrier
        DCD     INSTR_ISB_SY
        RETURN

;-------------------------------------------------------------------------------
; MMU configuration readers for the OEMInit log (OALCacheGlobalsInit, flush.c)
;
        LEAF_ENTRY OALReadSCTLR
        mrc     p15, 0, r0, c1, c0, 0           ; SCTLR
        RETURN

        LEAF_ENTRY OALReadACTLR
        mrc     p15, 0, r0, c1, c0, 1           ; ACTLR
        RETURN

        LEAF_ENTRY OALReadTTBR0
        mrc     p15, 0, r0, c2, c0, 0           ; TTBR0
        RETURN

        LEAF_ENTRY OALReadTTBR1
        mrc     p15, 0, r0, c2, c0, 1           ; TTBR1
        RETURN

        LEAF_ENTRY OALReadTTBCR
        mrc     p15, 0, r0, c2, c0, 2           ; TTBCR
        RETURN

        LEAF_ENTRY OALReadPRRR
        mrc     p15, 0, r0, c10, c2, 0          ; PRRR
        RETURN

        LEAF_ENTRY OALReadNMRR
        mrc     p15, 0, r0, c10, c2, 1          ; NMRR
        RETURN

;-------------------------------------------------------------------------------
; DWORD OEMARMCacheMode(void) - C and B bits for cached page table entries:
; write-back, as on raspi1 and the CE 7 ARMv7 reference BSP. Must return an
; immediate (called before the data sections are set up).
;
        LEAF_ENTRY OEMARMCacheMode
        mov     r0, #0x0C
        RETURN

        END
