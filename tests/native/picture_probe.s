; picture_probe.s: a boot block that shows one bitplane of a fixed pattern in a display window
; the tests choose, for the picture tests (NativeCore.*: the fork's crop, centring and window
; against PuAE's).
;
; Kickstart runs it from offset 12 of the boot block. It takes the machine (no interrupts, no
; DMA), fills 64 KB at $61000 with a pattern no two rows share, builds a copper list at $60000
; that points bitplane 1 there each frame, sets the display from the table at `params` and
; starts bitplane and copper DMA. Then it idles.
;
; `params` is the last 12 bytes of the code: DIWSTRT, DIWSTOP, DDFSTRT, DDFSTOP, BPLCON0 and
; BPL1MOD, which a test may overwrite. As built: a lores PAL screen of 320 x 256 from $2c81.
;
; Built with tests/native/build_probes.py (vasmm68k_mot -Fbin), which writes the bytes into
; tests/native/picture_probe.inc.

CUSTOM  equ $dff000
DIWSTRT equ $08e
DIWSTOP equ $090
DDFSTRT equ $092
DDFSTOP equ $094
DMACON  equ $096
INTENA  equ $09a
INTREQ  equ $09c
COP1LC  equ $080
COPJMP1 equ $088
BPLCON0 equ $100
BPLCON1 equ $102
BPLCON2 equ $104
BPL1MOD equ $108
COLOR00 equ $180
COLOR01 equ $182
COPLIST equ $60000
PLANE   equ $61000

        lea     CUSTOM,a5
        move.w  #$7fff,INTENA(a5)
        move.w  #$7fff,DMACON(a5)
        move.w  #$7fff,INTREQ(a5)
        lea     PLANE,a0
        move.l  #$12345678,d1
        move.l  #$9e3779b9,d2
        move.w  #16384-1,d0
.fill:
        move.l  d1,(a0)+
        add.l   d2,d1
        rol.l   #5,d1
        dbf     d0,.fill
        lea     COPLIST,a0
        move.l  #$00e00006,(a0)+        ; BPL1PTH $0006
        move.l  #$00e21000,(a0)+        ; BPL1PTL $1000
        move.l  #$fffffffe,(a0)+        ; the end
        lea     params(pc),a1
        move.w  (a1)+,DIWSTRT(a5)
        move.w  (a1)+,DIWSTOP(a5)
        move.w  (a1)+,DDFSTRT(a5)
        move.w  (a1)+,DDFSTOP(a5)
        move.w  (a1)+,BPLCON0(a5)
        move.w  (a1)+,BPL1MOD(a5)
        move.w  #0,BPLCON1(a5)
        move.w  #0,BPLCON2(a5)
        move.w  #$0123,COLOR00(a5)
        move.w  #$0fe8,COLOR01(a5)
        move.l  #COPLIST,COP1LC(a5)
        move.w  d0,COPJMP1(a5)
        move.w  #$8380,DMACON(a5)       ; SET, DMAEN, BPLEN, COPEN
.idle:
        bra.s   .idle
params:
        dc.w    $2c81,$2cc1,$0038,$00d0,$1200,$0000
