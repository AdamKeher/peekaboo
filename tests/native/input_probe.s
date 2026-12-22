; input_probe.s: a boot block that writes down what the game ports say, for the input tests
; (NativeCore.*: the same pushed input must give the same words on PuAE and the WinUAE core).
;
; Kickstart runs it from offset 12 of the boot block. It takes the machine (no interrupts, no
; DMA), turns the light pen latch on (BPLCON0 LPEN) and starts the pot counters. Then, over and
; over, it reads the beam (the light pen's latch while the pen has fired), and at each vertical
; blank it stores, at fixed addresses in chip RAM:
;
;   $100 POT0DAT    $102 POT1DAT    $104 JOY0DAT    $106 JOY1DAT
;   $108 CIA-A PRA (the fire buttons: bit 6 port 0, bit 7 port 1), $109 0
;   $10A POTGOR (the second and third buttons)
;   $10C VPOSR      $10E VHPOSR    (the last read before the vertical blank)
;   $110 the frames seen (a long)
;
; and restarts the pot counters (POTGO START), as a game reading a paddle does each frame.
;
; Built with tests/native/build_probes.py (vasmm68k_mot -Fbin), which writes the bytes
; into tests/native/input_probe.inc for the tests.

CUSTOM  equ $dff000
VPOSR   equ $004
VHPOSR  equ $006
JOY0DAT equ $00a
JOY1DAT equ $00c
POT0DAT equ $012
POT1DAT equ $014
POTGOR  equ $016
INTREQR equ $01e
POTGO   equ $034
DMACON  equ $096
INTENA  equ $09a
INTREQ  equ $09c
BPLCON0 equ $100
CIAAPRA equ $bfe001

        lea     CUSTOM,a5
        move.w  #$7fff,INTENA(a5)
        move.w  #$7fff,DMACON(a5)
        move.w  #$7fff,INTREQ(a5)
        move.w  #$0208,BPLCON0(a5)      ; colour, LPEN
        move.w  #$0001,POTGO(a5)        ; START: the pot counters count from the next line
        clr.l   $110.w
.beam:
        move.w  VPOSR(a5),d1
        move.w  VHPOSR(a5),d2
        move.w  INTREQR(a5),d0
        btst    #5,d0                   ; VERTB
        beq.s   .beam
        move.w  #$0020,INTREQ(a5)
        move.w  POT0DAT(a5),$100.w
        move.w  POT1DAT(a5),$102.w
        move.w  JOY0DAT(a5),$104.w
        move.w  JOY1DAT(a5),$106.w
        move.b  CIAAPRA,$108.w
        clr.b   $109.w
        move.w  POTGOR(a5),$10a.w
        move.w  d1,$10c.w
        move.w  d2,$10e.w
        move.w  #$0001,POTGO(a5)
        addq.l  #1,$110.w
        bra.s   .beam
