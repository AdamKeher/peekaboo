; regs_probe.s: a boot block that leaves known values in the CPU, a CIA and a custom register,
; for the debugger-basics tests (CoreDebuggerBasics.*: the same snapshot on PuAE and the WinUAE
; core, phase 2 group 1).
;
; Kickstart runs it from offset 12 of the boot block. It takes the machine (no interrupts, no
; DMA), writes COLOR00 = $0123 (the custom write shadow), stops CIA-B's two timers with
; TA = $1234 and TB = $5678 loaded (CRA/CRB 0, every CIA-B interrupt masked), then sets
;
;   D0-D6 = $DD000000 + n * $00111111     A0-A6 = $AA000000 + n * $00111111
;   D7    = the address of the loop below, the condition codes X, Z and C ($15)
;
; and loops there for ever (bra.s to itself: the PC stays on it, nothing changes the registers).
;
; Built with tests/native/build_probes.py (vasmm68k_mot -Fbin), which writes the bytes
; into tests/native/regs_probe.inc for the tests.

CUSTOM  equ $dff000
DMACON  equ $096
INTENA  equ $09a
INTREQ  equ $09c
COLOR00 equ $180
CIAB    equ $bfd000
CIATALO equ $400
CIATAHI equ $500
CIATBLO equ $600
CIATBHI equ $700
CIAICR  equ $d00
CIACRA  equ $e00
CIACRB  equ $f00

        lea     CUSTOM,a5
        move.w  #$7fff,INTENA(a5)
        move.w  #$7fff,DMACON(a5)
        move.w  #$7fff,INTREQ(a5)
        move.w  #$0123,COLOR00(a5)
        lea     CIAB,a4
        move.b  #$7f,CIAICR(a4)
        move.b  #$00,CIACRA(a4)         ; timer A stopped, continuous: writing TAHI loads it
        move.b  #$00,CIACRB(a4)
        move.b  #$34,CIATALO(a4)
        move.b  #$12,CIATAHI(a4)
        move.b  #$78,CIATBLO(a4)
        move.b  #$56,CIATBHI(a4)
        lea     .loop(pc),a0
        move.l  a0,d7
        move.l  #$DD000000,d0
        move.l  #$DD111111,d1
        move.l  #$DD222222,d2
        move.l  #$DD333333,d3
        move.l  #$DD444444,d4
        move.l  #$DD555555,d5
        move.l  #$DD666666,d6
        move.l  #$AA000000,a0
        move.l  #$AA111111,a1
        move.l  #$AA222222,a2
        move.l  #$AA333333,a3
        move.l  #$AA444444,a4
        move.l  #$AA555555,a5
        move.l  #$AA666666,a6
        move.w  #$0015,ccr
.loop:
        bra.s   .loop
