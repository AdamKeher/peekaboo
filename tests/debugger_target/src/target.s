; Peekaboo debugger target.
;
; A program whose every frame is known in advance, so the debugger's account of it can be
; checked: the beam position at a breakpoint, the chip-bus slots each agent took, the
; Copper's and the blitter's work, the profiler's counts, the watchpoints' hits. The values
; the checks expect come from this source (run_checks.py reads its labels and equates from
; the ELF) and from the Hardware Reference Manual's fixed rules - never from a run of the
; emulator. The README beside this folder says where the plan and the derivations are.
;
; Machine: A500 (68000, OCS, PAL). boot.s loads this image to K_ORIGIN and jumps to Entry;
; it takes the machine and never returns to the OS.
;
; Timing rules (the derivations are in the plan):
; - A 68000 bus access takes 2 colour clocks (CCK) and needs a chip-bus slot no DMA holds;
;   when DMA holds it the CPU waits 1 CCK. A PAL line is 227 CCK - odd - so a CPU in step
;   with the free slots on one line is out of step on the next.
; - QuietTiming runs on line K_QUIET_LINE, above the display window: no bitplane, Copper or
;   blitter DMA, and it starts after the line's refresh slots and ends before the next line.
;   Its CPU never waits, so its times follow from the 68000's instruction times alone.
; - BusyTiming runs in the display window (4 lores planes) and crosses lines: its times are
;   the instruction times plus the waits get_cpu_waits reports.
; - Timed code uses only instructions whose times are multiples of 4 cycles (no taken
;   branches, no DBF, no BSR), so no access is ever half a slot out.
; - Every mark is the same instruction, move.w #imm,abs.l (20 cycles = 10 CCK), so the time
;   from one mark's write to the next is one such instruction plus the code between them,
;   wherever in the instruction the write falls.
; - Nothing in a frame depends on data, so every frame takes exactly the same time.
;
; Every function ends at a <Name>_End label: build.py marks each label that has one as an ELF
; function (STT_FUNC) of that size, which is what the profiler and the call stack read.
;
; Frame timeline (PAL, 313 lines of 227 CCK):
;   line   0  VERTB -> the CPU wakes: checkpoint 0, trap #0, two CPU blits, STOP
;   line  19  Copper: INTREQ COPER -> the CPU wakes:
;   line  20    QuietTiming, then CallTree and WatchSection (lines 20-23), STOP
;   line  64  Copper: COLOR00 red bar (8 lines)
;   line 100  Copper: INTREQ COPER -> the CPU wakes: BusyTiming (lines 100-102), STOP
;   line 128  Copper: COLOR00 = the frame counter (8 lines; FrameWork patches the MOVE)
;   line 160  Copper: waits for the blitter, starts an A->D copy blit; at 164 marks its end
;   line 240  Copper: 18 MOVEs to the no-op register $1FE (marks $C1, 16 x $C0, $C2)
;   line 242  Copper: 34 MOVEs to $1FE (marks $C3, 32 x $C0, $C4)
;   line 250  Copper: COPJMP2 -> Cop2List (mark $D1)
;
; Marks written to $DFF1FE (get_register_log, and get_dma_slots' from/to):
;   CPU     $A001-$A003 QuietTiming, $A011-$A013 BusyTiming, $B001 WatchSection,
;           $E001/$E002 around the XOR blit, $E003/$E004 around the clear blit
;   Copper  $00E5/$00E6 around the copy blit, $00C1-$00C4 the MOVE blocks, $00D1 COP2
;   Stage 2 $F001/$F002 around the CIA timer's start, $F003 its level-2 handler,
;           $F011 before the CPU's own level-3 request, $F021 before the disk DMA starts
;
; Stage 2 (on request). StageRequest is 0 unless the runner writes it (write_memory); the
; frame's tail - after BusyTiming, the CPU otherwise idle until line 0 - then runs Stage2 for
; each bit set, every frame until the runner writes K_REQ_OFF, which turns everything back off
; and clears the word. So a frame with no request is exactly stage 1's, and each stage 2 check
; group arms only what it checks:
;   sprite   sprite 0 at K_SPR_* (lines 60-75, idle CPU lines), sprites 1-7 a null sprite
;   audio    channel 0: K_AUD_PER, K_AUD_LEN, K_AUD_VOL, started once and left to run; its
;            level-4 interrupt counted by Level4Handler
;   cia      CIA-A timer A one-shot of K_CIA_COUNT E clocks, its level-2 interrupt taken by
;            Level2Handler (CIA accesses wait for the E clock, so this one comes last)
;   addrerr  a word read at an odd address (AddrErrSite); AddrErrHandler keeps the group 0
;            frame in AddrErrSeen and resumes at AddrErrResume
;   irqtime  the CPU itself requests COPER (level 3) at IrqRequestSite, then runs NOPs
;   disk     DF0's motor on, K_DISK_SPIN frames, then a DSKLEN read of DiskWords words of the
;            head's track (cylinder 0, where the bootblock left it) to K_DISK_BUF; again
;            when the runner asks

        section text,code

; ---------------------------------------------------------------------------------------
; Constants. vasm puts every equate in the ELF's symbol table; run_checks.py reads the K_
; ones from there.
; ---------------------------------------------------------------------------------------

K_ORIGIN        equ     $20000          ; link and load address (boot.s, build.py)
K_PLANES        equ     $50000          ; bitplane 1; plane n is at K_PLANES + n*K_PLANE_SIZE
K_PLANE_SIZE    equ     40*256
K_NPLANES       equ     4
K_STACK_TOP     equ     $7fff0

K_DIWSTRT       equ     $2c81           ; display window: lines $2c..$12b, 256 lines
K_DIWSTOP       equ     $2cc1
K_DDFSTRT       equ     $0038           ; data fetch: 20 lores fetch units, 320 pixels
K_DDFSTOP       equ     $00d0
K_BPLCON0       equ     $4200           ; 4 planes, lores, colour
K_DMACON        equ     $83c0           ; SET | DMAEN | BPLEN | COPEN | BLTEN
K_INTENA        equ     $c030           ; SET | INTEN | VERTB | COPER

K_XOR_BLTCON0   equ     $0d3c           ; USEA | USEB | USED, D = A xor B
K_XOR_W         equ     4               ; words
K_XOR_H         equ     16              ; rows
K_CLR_BLTCON0   equ     $0100           ; USED, minterm 0: clear
K_CLR_W         equ     20
K_CLR_H         equ     8
K_COPY_BLTCON0  equ     $09f0           ; USEA | USED, D = A
K_COPY_W        equ     2
K_COPY_H        equ     8

K_QUIET_LINE    equ     20              ; QuietTiming's line
K_QUIET_WAIT_H  equ     $50             ; the Copper's COPER on the line before, this far in
K_BUSY_LINE     equ     100             ; the Copper wakes BusyTiming here
K_RED_LINE      equ     64
K_BAR_LINE      equ     128
K_BLIT_LINE     equ     160
K_MARKS_A_LINE  equ     240
K_MARKS_B_LINE  equ     242
K_COP2_LINE     equ     250
K_MARKS_A_N     equ     16              ; filler MOVEs between the Copper's marks
K_MARKS_B_N     equ     32
K_QUIET_N1      equ     16              ; NOPs in QuietTiming's two blocks
K_QUIET_N2      equ     48
K_BUSY_N1       equ     64              ; NOPs in BusyTiming's two blocks
K_BUSY_N2       equ     128
K_MARK_CYCLES   equ     20              ; move.w #imm,abs.l: 68000 cycles
K_WATCH_WORD_V  equ     $1234           ; what WatchWriteSite writes, every frame
K_RECURSE_DEPTH equ     4

; Stage 2 (see the header). StageRequest's bits:
K_REQ_SPRITE    equ     $0001
K_REQ_AUDIO     equ     $0002
K_REQ_CIA       equ     $0004
K_REQ_ADDRERR   equ     $0008
K_REQ_IRQTIME   equ     $0010
K_REQ_DISK      equ     $0020
K_REQ_OFF       equ     $8000

; Sprite 0: K_SPR_H lines from line K_SPR_VSTART, at lores HSTART K_SPR_HSTART. Each line is
; DATA $F0F0, DATB $FF00: pens 19, 18, 17 (4 pixels each), then 4 transparent pixels. BPLCON2 is
; 0, which puts playfield 1 in front of every sprite (HRM), so the sprite shows only over the
; playfield's colour 0: word column 16, lores x $181-$190. HSTART $180 is its left edge (HSTART
; $80 is a $81 window's).
K_SPR_VSTART    equ     60
K_SPR_H         equ     16
K_SPR_HSTART    equ     $180
K_SPR_VSTOP     equ     K_SPR_VSTART+K_SPR_H
K_SPR_POS       equ     ((K_SPR_VSTART&$ff)<<8)|((K_SPR_HSTART>>1)&$ff)
K_SPR_CTL       equ     ((K_SPR_VSTOP&$ff)<<8)|((K_SPR_VSTART>>8)<<2)|((K_SPR_VSTOP>>8)<<1)|(K_SPR_HSTART&1)
K_SPR_DATA      equ     $f0f0
K_SPR_DATB      equ     $ff00
K_SPR_COLOR17   equ     $0f80           ; not in the playfield's palette
K_SPR_COLOR18   equ     $08f0
K_SPR_COLOR19   equ     $008f

; Audio channel 0. A word is two samples, so at a period of 227 the channel wants a word every
; 454 colour clocks: exactly every second line (a PAL line is 227). One word a line is the most a
; channel gets (HRM: hence the minimum period of 124); a period under that is an under-run, which
; an emulator may treat as it likes, so the checks keep to this one.
K_AUD_PER       equ     227
K_AUD_LEN       equ     32              ; words: the interrupt comes every K_AUD_LEN words
K_AUD_VOL       equ     48

K_CIA_COUNT     equ     2000            ; E clocks (5 CCK each): about 44 lines

K_DISK_BUF      equ     $40000
K_DISK_WORDS    equ     544             ; one sector after the sync: 541 words, and a margin
K_DISK_SPIN     equ     25              ; frames from motor on to the read
K_DISK_SYNC     equ     $4489

CUSTOM          equ     $dff000
DMACONR         equ     $002
INTREQR         equ     $01e
DSKPTH          equ     $020
DSKLEN          equ     $024
COPCON          equ     $02e
BLTCON0         equ     $040
BLTCON1         equ     $042
BLTAFWM         equ     $044
BLTALWM         equ     $046
BLTBPT          equ     $04c
BLTAPT          equ     $050
BLTDPT          equ     $054
BLTSIZE         equ     $058
BLTBMOD         equ     $062
BLTAMOD         equ     $064
BLTDMOD         equ     $066
COP1LC          equ     $080
COP2LC          equ     $084
COPJMP1         equ     $088
COPJMP2         equ     $08a
DSKSYNC         equ     $07e
DIWSTRT         equ     $08e
DIWSTOP         equ     $090
DDFSTRT         equ     $092
DDFSTOP         equ     $094
DMACON          equ     $096
INTENA          equ     $09a
INTREQ          equ     $09c
ADKCON          equ     $09e
AUD0LC          equ     $0a0
AUD0LEN         equ     $0a4
AUD0PER         equ     $0a6
AUD0VOL         equ     $0a8
BPL1PTH         equ     $0e0
SPR0PTH         equ     $120
SPR0CTL         equ     $142
BPLCON0         equ     $100
BPLCON1         equ     $102
BPLCON2         equ     $104
BPL1MOD         equ     $108
BPL2MOD         equ     $10a
COLOR00         equ     $180
NOOP            equ     $1fe

CIAA_PRA        equ     $bfe001
CIAA_TALO       equ     $bfe401
CIAA_TAHI       equ     $bfe501
CIAA_ICR        equ     $bfed01
CIAA_CRA        equ     $bfee01
CIAB_PRB        equ     $bfd100
CIAB_ICR        equ     $bfdd00

; ENGINE9000's guest debug registers, which Peekaboo answers (src/core/GuestDebug.h)
GD_CHECKPOINT   equ     $fc0020
GD_PRESENT      equ     $fc002c
GD_CP_NAME      equ     $fc0100
GD_CTR_NAME     equ     $fc0200
GD_COUNTER      equ     $fc0300

; A mark: the same 20-cycle instruction every time.
MARK    macro
        move.w  #\1,CUSTOM+NOOP
        endm
CHECKPOINT macro
        move.w  #\1,GD_CHECKPOINT
        endm

; ---------------------------------------------------------------------------------------
; Entry: called by boot.s in user mode, in the strap's task.
; ---------------------------------------------------------------------------------------

Entry:
        move.l  4.w,a6
        lea     SuperStart(pc),a5
        jsr     -30(a6)                 ; exec Supervisor(): carry on in supervisor mode
SuperStart:
        move.w  #$2700,sr
        lea     K_STACK_TOP,sp
        lea     CUSTOM,a6
        move.w  #$7fff,INTENA(a6)
        move.w  #$7fff,INTREQ(a6)
        move.w  #$7fff,INTREQ(a6)
        move.w  #$7fff,DMACON(a6)
        move.b  #$7f,CIAA_ICR           ; no CIA interrupts
        move.b  #$7f,CIAB_ICR
        tst.b   CIAA_ICR
        tst.b   CIAB_ICR

        bsr.w   InstallVectors
        bsr.w   FillPlanes
        bsr.w   PatchCopper

        move.l  #NameFrame,GD_CP_NAME+0*4
        move.l  #NameQuiet1,GD_CP_NAME+1*4
        move.l  #NameQuiet2,GD_CP_NAME+2*4
        move.l  #NameCalls,GD_CP_NAME+3*4
        move.l  #NameWatch,GD_CP_NAME+4*4
        move.l  #NameIdle,GD_CP_NAME+5*4
        move.l  #NameBusy1,GD_CP_NAME+6*4
        move.l  #NameBusy2,GD_CP_NAME+7*4
        move.l  #NameTail,GD_CP_NAME+8*4
        move.l  #NameFrames,GD_CTR_NAME+0*4

        move.w  #2,COPCON(a6)           ; CDANG: the Copper may write the blitter
        move.l  #CopperList,COP1LC(a6)
        move.w  d0,COPJMP1(a6)
        move.w  #K_DMACON,DMACON(a6)
        move.w  #K_INTENA,INTENA(a6)
        move.w  #$2000,sr

; ---------------------------------------------------------------------------------------
; The frame loop.
; ---------------------------------------------------------------------------------------

Entry_End:
MainLoop:
        bsr.w   WaitVbl
FrameTop:
        CHECKPOINT 0
        move.l  FrameCounter,GD_COUNTER+0*4
        bsr.w   FrameWork
        bsr.w   WaitCoper               ; the Copper's line-19 interrupt
        bsr.w   QuietTiming
        bsr.w   CallTree
        bsr.w   WatchSection
        CHECKPOINT 5
        bsr.w   WaitCoper               ; the Copper's line-100 interrupt
        bsr.w   BusyTiming
        CHECKPOINT 8
        move.w  #0,GD_PRESENT
        tst.w   StageRequest            ; stage 2's checks only (see the header)
        beq.w   MainLoop
        bsr.w   Stage2
        bra.w   MainLoop

MainLoop_End:

; Before the Copper's first interrupt: per-frame state, one deliberate exception, the CPU's
; two blits, each between two marks.
FrameWork:
        moveq   #0,d5                   ; Inner's calls this frame
        moveq   #0,d2                   ; RevSite adds 7
TrapSite:
        trap    #0
        move.w  FrameCounter+2,d0
        and.w   #$0fff,d0
        move.w  d0,CopBarValue          ; the Copper paints it at line 128
        bsr.w   WaitBlit
        move.w  #K_XOR_BLTCON0,BLTCON0(a6)
        move.w  #0,BLTCON1(a6)
        move.l  #$ffffffff,BLTAFWM(a6)  ; AFWM and ALWM
        move.w  #0,BLTAMOD(a6)
        move.w  #0,BLTBMOD(a6)
        move.w  #0,BLTDMOD(a6)
        move.l  #XorSrcA,BLTAPT(a6)
        move.l  #XorSrcB,BLTBPT(a6)
        move.l  #XorDst,BLTDPT(a6)
        MARK    $e001
XorBlitStart:
        move.w  #(K_XOR_H<<6)|K_XOR_W,BLTSIZE(a6)
        bsr.w   WaitBlit
        MARK    $e002
        move.w  #K_CLR_BLTCON0,BLTCON0(a6)
        move.w  #0,BLTCON1(a6)
        move.w  #0,BLTDMOD(a6)
        move.l  #ClearDst,BLTDPT(a6)
        MARK    $e003
ClearBlitStart:
        move.w  #(K_CLR_H<<6)|K_CLR_W,BLTSIZE(a6)
        bsr.w   WaitBlit
        MARK    $e004
        rts

FrameWork_End:
WaitBlit:
        btst    #6,DMACONR(a6)          ; the first test can read stale on an A1000 Agnus
.wait:
        btst    #6,DMACONR(a6)
        bne.s   .wait
        rts

WaitBlit_End:
WaitVbl:
        clr.b   VblFlag
.wait:
        stop    #$2000
        tst.b   VblFlag
        beq.s   .wait
        rts

WaitVbl_End:
WaitCoper:
        clr.b   CoperFlag
.wait:
        stop    #$2000
        tst.b   CoperFlag
        beq.s   .wait
        rts

WaitCoper_End:

; Line K_QUIET_LINE, no DMA but refresh, which is over before it starts: a NOP is 4 cycles =
; 2 CCK and a mark-to-mark gap is 2 * NOPs + 2 * K_MARK_CYCLES / 2 CCK (the checkpoint and
; the mark), with nothing to wait for.
QuietTiming:
        CHECKPOINT 1
        MARK    $a001
QuietNops1:
        rept    K_QUIET_N1
        nop
        endr
QuietNops1End:
        CHECKPOINT 2
        MARK    $a002
QuietNops2:
        rept    K_QUIET_N2
        nop
        endr
QuietNops2End:
        CHECKPOINT 3
        MARK    $a003
        rts

QuietTiming_End:

; A call tree with known counts: 4 Outer calls, 16 Inner calls a frame. JSR abs.l (20
; cycles) and RTS (16) keep every access slot-aligned.
CallTree:
CallOuter1:
        jsr     Outer
CallOuter2:
        jsr     Outer
        jsr     Outer
        jsr     Outer
RevSite:
        addq.w  #7,d2
RevAfter:
        moveq   #K_RECURSE_DEPTH,d0
        jsr     Recurse
        rts

CallTree_End:
Outer:
        jsr     Inner
OuterCall2:
        jsr     Inner
        jsr     Inner
        jsr     Inner
OuterRts:
        rts

Outer_End:
Inner:
        addq.w  #1,d5                   ; how many times Inner has run this frame
InnerNop:
        nop
InnerRts:
        rts

Inner_End:

; Depth d0: Recurse calls itself until d0 reaches 0, K_RECURSE_DEPTH levels deep.
Recurse:
        subq.w  #1,d0
        beq.s   RecurseBottom
        jsr     Recurse
        rts
RecurseBottom:
        rts

Recurse_End:

; Watchpoint targets. WatchWriteSite is the same instruction as the mark before it, so its
; write comes K_MARK_CYCLES / 2 CCK after the mark's, plus any wait.
WatchSection:
        CHECKPOINT 4
        MARK    $b001
WatchWriteSite:
        move.w  #K_WATCH_WORD_V,WatchWord
        move.w  FrameCounter+2,d4
WatchVarSite:
        move.w  d4,WatchVar             ; the frame counter's low word
WatchReadSite:
        move.w  WatchRead,d3
WatchEnd:
        rts

WatchSection_End:

; In the display window, crossing lines: the instruction times plus the CPU's waits.
BusyTiming:
        CHECKPOINT 6
        MARK    $a011
BusyNops1:
        rept    K_BUSY_N1
        nop
        endr
BusyNops1End:
        CHECKPOINT 7
        MARK    $a012
BusyNops2:
        rept    K_BUSY_N2
        nop
        endr
BusyNops2End:
        MARK    $a013
        rts

BusyTiming_End:

; ---------------------------------------------------------------------------------------
; Stage 2: what the runner asks for in StageRequest, at the frame's tail. The CIA comes last:
; its accesses wait for the E clock, which shifts everything after them in the frame.
; ---------------------------------------------------------------------------------------

Stage2:
        move.w  StageRequest,d1
        bmi.w   Stage2Off
        btst    #0,d1
        beq.s   .noSprite
        bsr.w   SpriteRun
.noSprite:
        btst    #1,d1
        beq.s   .noAudio
        bsr.w   AudioRun
.noAudio:
        btst    #3,d1
        beq.s   .noAddrErr
        bsr.w   AddrErrRun
.noAddrErr:
        btst    #4,d1
        beq.s   .noIrqTime
        bsr.w   IrqTimeRun
.noIrqTime:
        btst    #5,d1
        beq.s   .noDisk
        bsr.w   DiskRun
.noDisk:
        btst    #2,d1
        beq.s   .noCia
        bsr.w   CiaRun
.noCia:
        rts

Stage2_End:

; Everything back as stage 1 has it, then the request is cleared.
Stage2Off:
        move.w  #$0031,DMACON(a6)       ; sprites, audio 0 and disk DMA off
        move.w  #$008a,INTENA(a6)       ; AUD0, PORTS, DSKBLK off
        move.w  #$008a,INTREQ(a6)
        move.w  #$008a,INTREQ(a6)
        move.w  #0,SPR0CTL(a6)          ; disarms sprite 0
        move.w  #$4000,DSKLEN(a6)
        move.l  #UnexpectedException,$0c.w
        move.b  #$7f,CIAA_ICR
        move.b  #0,CIAA_CRA
        tst.b   CIAA_ICR
        tst.w   DiskState
        beq.s   .motorOff
        bsr.w   DiskMotorOff
.motorOff:
        clr.w   DiskState
        clr.w   StageRequest
        rts

Stage2Off_End:

; Sprite 0 at K_SPR_*, sprites 1-7 a null sprite. The pointers are written here, after
; sprite 0's last line, for the next frame's first sprite fetch.
SpriteRun:
        move.l  #TestSprite,SPR0PTH(a6)
        move.l  #NullSprite,d0
        move.l  d0,SPR0PTH+1*4(a6)
        move.l  d0,SPR0PTH+2*4(a6)
        move.l  d0,SPR0PTH+3*4(a6)
        move.l  d0,SPR0PTH+4*4(a6)
        move.l  d0,SPR0PTH+5*4(a6)
        move.l  d0,SPR0PTH+6*4(a6)
        move.l  d0,SPR0PTH+7*4(a6)
        move.w  #K_SPR_COLOR17,COLOR00+17*2(a6)
        move.w  #K_SPR_COLOR18,COLOR00+18*2(a6)
        move.w  #K_SPR_COLOR19,COLOR00+19*2(a6)
        move.w  #$8020,DMACON(a6)       ; SPREN
        rts

SpriteRun_End:

; Channel 0 started once: the registers, its interrupt, DMA on. Then it runs on its own.
AudioRun:
        btst    #0,DMACONR+1(a6)        ; AUD0EN: running already
        bne.s   AudioRunning
        move.l  #AudSample,AUD0LC(a6)
        move.w  #K_AUD_LEN,AUD0LEN(a6)
        move.w  #K_AUD_PER,AUD0PER(a6)
        move.w  #K_AUD_VOL,AUD0VOL(a6)
        move.w  #$8080,INTENA(a6)       ; AUD0: level 4
AudioStart:
        move.w  #$8201,DMACON(a6)       ; DMAEN | AUD0EN
AudioRunning:
        rts

AudioRun_End:

; A word read at an odd address: a 68000 address error. The handler keeps the frame and
; resumes at AddrErrResume.
AddrErrRun:
        move.l  #AddrErrHandler,$0c.w
        lea     OddTarget,a0
        move.w  #$2000,sr               ; supervisor, IPL 0, X clear
        moveq   #0,d0                   ; CCR: Z set, N V C clear: SR $2004
AddrErrSite:
        move.w  (a0),d0
AddrErrResume:
        rts

AddrErrRun_End:

; The CPU requests COPER itself, then runs NOPs: the interrupt is taken at one of their
; boundaries, so its entry time follows from the 68000's times.
IrqTimeRun:
        MARK    $f011
IrqRequestSite:
        move.w  #$8010,INTREQ(a6)
IrqSled:
        rept    16
        nop
        endr
IrqSledEnd:
        rts

IrqTimeRun_End:

; DF0: state 0 motor on; 1 wait DiskWait frames, then start a read of DiskWords words; 2 wait
; for DSKBLK, then stop the DMA; 3 done, the motor on. For another read the runner writes
; DiskWords, DiskWait 1 and DiskState 1.
DiskRun:
        move.w  DiskState,d0
        bne.s   DiskWaitSpin
        move.b  #$ff,CIAB_PRB           ; deselected, motor line off, side 0
        move.b  #$7f,CIAB_PRB           ; motor line on
        move.b  #$77,CIAB_PRB           ; select DF0: its motor latches on
        move.b  CIAA_PRA,DiskPra        ; RDY and TK0 as the drive answers them now
        move.w  #K_DISK_SPIN,DiskWait
        move.w  #1,DiskState
        rts
DiskWaitSpin:
        cmp.w   #1,d0
        bne.s   DiskWaitRead
        subq.w  #1,DiskWait
        bne.s   DiskIdle
        move.w  #K_DISK_SYNC,DSKSYNC(a6)
        move.w  #$7f00,ADKCON(a6)
        move.w  #$9500,ADKCON(a6)       ; MFMPREC | WORDSYNC | FAST: MFM, 2 us cells
        move.l  #K_DISK_BUF,DSKPTH(a6)
        move.w  #$0002,INTREQ(a6)       ; DSKBLK
        move.w  #$8210,DMACON(a6)       ; DMAEN | DSKEN
        move.w  #$4000,DSKLEN(a6)
        move.w  DiskWords,d0
        or.w    #$8000,d0
        MARK    $f021
        move.w  d0,DSKLEN(a6)
DskLenSite:
        move.w  d0,DSKLEN(a6)
        move.w  #2,DiskState
DiskIdle:
        rts
DiskWaitRead:
        cmp.w   #2,d0
        bne.s   DiskIdle
        btst    #1,INTREQR+1(a6)        ; DSKBLK: the read finished
        beq.s   DiskIdle
        move.w  #$4000,DSKLEN(a6)
        move.w  #$0002,INTREQ(a6)
        move.w  #$0010,DMACON(a6)
        addq.w  #1,DiskDone             ; the motor stays on: Stage2Off turns it off
        move.w  #3,DiskState
        rts

DiskRun_End:
DiskMotorOff:
        move.b  #$ff,CIAB_PRB
        move.b  #$f7,CIAB_PRB           ; select DF0 with the motor line off
        move.b  #$ff,CIAB_PRB
        rts

DiskMotorOff_End:

; CIA-A timer A, one-shot: counts K_CIA_COUNT E clocks, then interrupts on level 2.
CiaRun:
        MARK    $f001
        tst.b   CIAA_ICR                ; clears anything pending
        move.b  #$7f,CIAA_ICR
        move.b  #$81,CIAA_ICR           ; TA only
        move.b  #$08,CIAA_CRA           ; one-shot, stopped
        move.b  #K_CIA_COUNT&$ff,CIAA_TALO
CiaStartSite:
        move.b  #K_CIA_COUNT>>8,CIAA_TAHI ; one-shot: this write loads the timer and starts it
        MARK    $f002
        move.w  #$8008,INTENA(a6)       ; PORTS: level 2
        rts

CiaRun_End:

; ---------------------------------------------------------------------------------------
; Interrupts and exceptions.
; ---------------------------------------------------------------------------------------

Level3Handler:
        movem.l d0/a6,-(sp)
        lea     CUSTOM,a6
        move.w  INTREQR(a6),d0
        btst    #5,d0                   ; VERTB
        beq.s   .notVertb
        addq.l  #1,FrameCounter
        st      VblFlag
        move.w  #$0020,INTREQ(a6)
        move.w  #$0020,INTREQ(a6)
.notVertb:
        btst    #4,d0                   ; COPER
        beq.s   .notCoper
        st      CoperFlag
        move.w  #$0010,INTREQ(a6)
        move.w  #$0010,INTREQ(a6)
.notCoper:
        movem.l (sp)+,d0/a6
        rte

Level3Handler_End:
TrapHandler:
        addq.l  #1,TrapCount
        rte

TrapHandler_End:

; Stage 2's handlers. Level 2: the CIA-A timer (CiaRun). Reading the ICR clears it and lets
; INT2 go, so INTREQ's PORTS bit can be cleared after it.
Level2Handler:
        move.w  #$f003,CUSTOM+NOOP      ; a mark, as the first instruction
        move.b  CIAA_ICR,CiaIcr
        move.w  #$0008,CUSTOM+INTREQ
        move.w  #$0008,CUSTOM+INTREQ
        addq.l  #1,CiaCount
        rte

Level2Handler_End:
; Level 4: audio channel 0 (AudioRun).
Level4Handler:
        move.w  #$0080,CUSTOM+INTREQ
        move.w  #$0080,CUSTOM+INTREQ
        addq.l  #1,AudIntCount
        rte

Level4Handler_End:
; Vector 3 while AddrErrRun is armed: keep the 68000's group 0 frame (7 words: access word,
; access address, instruction register, SR, PC), drop its first 4 words and resume.
AddrErrHandler:
        move.l  (sp),AddrErrSeen
        move.l  4(sp),AddrErrSeen+4
        move.l  8(sp),AddrErrSeen+8
        move.w  12(sp),AddrErrSeen+12
        addq.l  #1,AddrErrCount
        addq.l  #8,sp                   ; a short frame is left: SR, PC
        move.l  #AddrErrResume,2(sp)
        rte

AddrErrHandler_End:

; Anything else is a failure the checks report: the frame it left is kept in FatalFrame.
UnexpectedException:
        move.w  #$2700,sr
        move.l  #1,FatalFlag
        movem.l (sp),d0-d3
        movem.l d0-d3,FatalFrame
        lea     CUSTOM,a6
        move.w  #$7fff,DMACON(a6)
.halt:
        move.w  #$0f00,COLOR00(a6)
        bra.s   .halt

UnexpectedException_End:
InstallVectors:
        lea     $8.w,a0                 ; bus error .. line F, and the reserved ones after
        move.l  #UnexpectedException,d0
        moveq   #(($60-$8)/4)-1,d1
.exceptions:
        move.l  d0,(a0)+
        dbf     d1,.exceptions
        lea     $64.w,a0                ; levels 1-7
        moveq   #7-1,d1
.levels:
        move.l  d0,(a0)+
        dbf     d1,.levels
        move.l  #Level3Handler,$6c.w
        move.l  #TrapHandler,$80.w      ; trap #0
        move.l  #Level2Handler,$68.w    ; stage 2: reached only once its INTENA bit is on
        move.l  #Level4Handler,$70.w
        rts

InstallVectors_End:

; Plane p of word column c is all ones when bit p of c is set: column c shows colour c & 15.
FillPlanes:
        lea     K_PLANES,a0
        moveq   #0,d3                   ; plane
.plane:
        move.w  #256-1,d2
.line:
        moveq   #0,d1                   ; word column
.column:
        moveq   #0,d0
        btst    d3,d1
        beq.s   .store
        moveq   #-1,d0
.store:
        move.w  d0,(a0)+
        addq.w  #1,d1
        cmp.w   #20,d1
        bne.s   .column
        dbf     d2,.line
        addq.w  #1,d3
        cmp.w   #K_NPLANES,d3
        bne.s   .plane
        rts

FillPlanes_End:

; The Copper list holds addresses of the image, which have no 16-bit halves an ELF
; relocation can express, so they are filled in here.
PatchCopper:
        move.l  #CopySrc,d0
        move.w  d0,CopBltAptL+2
        swap    d0
        move.w  d0,CopBltAptH+2
        move.l  #CopyDst,d0
        move.w  d0,CopBltDptL+2
        swap    d0
        move.w  d0,CopBltDptH+2
        move.l  #Cop2List,d0
        move.w  d0,CopCop2L+2
        swap    d0
        move.w  d0,CopCop2H+2
        rts

PatchCopper_End:

; ---------------------------------------------------------------------------------------
; Data.
; ---------------------------------------------------------------------------------------

        cnop    0,4
FrameCounter:   dc.l    0               ; VERTB interrupts taken
TrapCount:      dc.l    0               ; trap #0 taken
FatalFlag:      dc.l    0               ; 1: an unexpected exception halted the program
FatalFrame:     ds.l    4               ; the first 16 bytes of its stack frame
WatchWord:      dc.w    0
WatchVar:       dc.w    0
WatchRead:      dc.w    $5a5a
VblFlag:        dc.b    0
CoperFlag:      dc.b    0
MagicText:      dc.b    "PEEKABOO DEBUGGER TARGET",0
        cnop    0,4
MagicLong:      dc.l    $deadbeef,$01234567

; Stage 2.
StageRequest:   dc.w    0               ; K_REQ_* bits, written by the runner
DiskState:      dc.w    0               ; DiskRun's state, 0-3
DiskWait:       dc.w    0               ; frames left before the read starts
DiskDone:       dc.w    0               ; reads finished
DiskWords:      dc.w    K_DISK_WORDS    ; the next read's length
DiskPra:        dc.b    0               ; CIA-A PRA when the motor went on
CiaIcr:         dc.b    0               ; the ICR Level2Handler read
        cnop    0,4
CiaCount:       dc.l    0               ; level-2 interrupts taken
AudIntCount:    dc.l    0               ; level-4 interrupts taken
AddrErrCount:   dc.l    0               ; address errors taken
AddrErrSeen:    ds.w    7               ; the last group 0 frame, as stacked
        cnop    0,4
AddrErrData:    dc.w    $1234,$5678
OddTarget       equ     AddrErrData+1
TestSprite:
        dc.w    K_SPR_POS,K_SPR_CTL
        rept    K_SPR_H
        dc.w    K_SPR_DATA,K_SPR_DATB
        endr
        dc.w    0,0                     ; the next POS/CTL: nothing more this frame
NullSprite:
        dc.w    0,0
AudSample:
        rept    K_AUD_LEN/2
        dc.w    $4040,$c0c0
        endr

NameFrame:      dc.b    "frame",0
NameQuiet1:     dc.b    "quiet16",0
NameQuiet2:     dc.b    "quiet48",0
NameCalls:      dc.b    "calls",0
NameWatch:      dc.b    "watch",0
NameIdle:       dc.b    "idle",0
NameBusy1:      dc.b    "busy64",0
NameBusy2:      dc.b    "busy128",0
NameTail:       dc.b    "tail",0
NameFrames:     dc.b    "frames",0

        cnop    0,4
XorSrcA:
        rept    K_XOR_H
        dc.w    $ff00,$f0f0,$cccc,$aaaa
        endr
XorSrcB:
        rept    K_XOR_H
        dc.w    $0ff0,$3c3c,$5a5a,$ffff
        endr
XorDst:
        ds.w    K_XOR_W*K_XOR_H
ClearDst:
        dcb.w   K_CLR_W*K_CLR_H,$ffff
CopySrc:
        rept    K_COPY_H
        dc.w    $8001,$c003
        endr
CopyDst:
        ds.w    K_COPY_W*K_COPY_H

; ---------------------------------------------------------------------------------------
; Copper lists.
; ---------------------------------------------------------------------------------------

        cnop    0,4
CopperList:
        dc.w    DIWSTRT,K_DIWSTRT
        dc.w    DIWSTOP,K_DIWSTOP
        dc.w    DDFSTRT,K_DDFSTRT
        dc.w    DDFSTOP,K_DDFSTOP
        dc.w    BPLCON0,K_BPLCON0
        dc.w    BPLCON1,0
        dc.w    BPLCON2,0
        dc.w    BPL1MOD,0
        dc.w    BPL2MOD,0
        dc.w    BPL1PTH+0,(K_PLANES+0*K_PLANE_SIZE)>>16
        dc.w    BPL1PTH+2,(K_PLANES+0*K_PLANE_SIZE)&$ffff
        dc.w    BPL1PTH+4,(K_PLANES+1*K_PLANE_SIZE)>>16
        dc.w    BPL1PTH+6,(K_PLANES+1*K_PLANE_SIZE)&$ffff
        dc.w    BPL1PTH+8,(K_PLANES+2*K_PLANE_SIZE)>>16
        dc.w    BPL1PTH+10,(K_PLANES+2*K_PLANE_SIZE)&$ffff
        dc.w    BPL1PTH+12,(K_PLANES+3*K_PLANE_SIZE)>>16
        dc.w    BPL1PTH+14,(K_PLANES+3*K_PLANE_SIZE)&$ffff
CopPalette:
        dc.w    COLOR00+0,$000,COLOR00+2,$fff,COLOR00+4,$f00,COLOR00+6,$0f0
        dc.w    COLOR00+8,$00f,COLOR00+10,$ff0,COLOR00+12,$0ff,COLOR00+14,$f0f
        dc.w    COLOR00+16,$888,COLOR00+18,$800,COLOR00+20,$080,COLOR00+22,$008
        dc.w    COLOR00+24,$880,COLOR00+26,$088,COLOR00+28,$808,COLOR00+30,$444
CopQuiet:
        dc.w    ((K_QUIET_LINE-1)<<8)|K_QUIET_WAIT_H|1,$fffe
        dc.w    INTREQ,$8010            ; COPER: QuietTiming
CopRed:
        dc.w    (K_RED_LINE<<8)|$07,$fffe
        dc.w    COLOR00,$0f00
        dc.w    ((K_RED_LINE+8)<<8)|$07,$fffe
        dc.w    COLOR00,$0000
CopBusy:
        dc.w    (K_BUSY_LINE<<8)|$07,$fffe
        dc.w    INTREQ,$8010            ; COPER: BusyTiming
CopBar:
        dc.w    (K_BAR_LINE<<8)|$07,$fffe
CopBarMove:
        dc.w    COLOR00
CopBarValue:
        dc.w    0                       ; the frame counter, written by FrameWork
        dc.w    ((K_BAR_LINE+8)<<8)|$07,$fffe
        dc.w    COLOR00,$0000
CopBlit:
        dc.w    (K_BLIT_LINE<<8)|$07,$7ffe  ; BFD clear: also wait for the blitter
        dc.w    BLTCON0,K_COPY_BLTCON0
        dc.w    BLTCON1,0
        dc.w    BLTAFWM,$ffff
        dc.w    BLTALWM,$ffff
        dc.w    BLTAMOD,0
        dc.w    BLTDMOD,0
CopBltAptH:
        dc.w    BLTAPT,0
CopBltAptL:
        dc.w    BLTAPT+2,0
CopBltDptH:
        dc.w    BLTDPT,0
CopBltDptL:
        dc.w    BLTDPT+2,0
        dc.w    NOOP,$00e5
CopBlitStart:
        dc.w    BLTSIZE,(K_COPY_H<<6)|K_COPY_W
        dc.w    ((K_BLIT_LINE+4)<<8)|$07,$7ffe
        dc.w    NOOP,$00e6
CopMarksA:
        dc.w    (K_MARKS_A_LINE<<8)|$07,$fffe
        dc.w    NOOP,$00c1
        rept    K_MARKS_A_N
        dc.w    NOOP,$00c0
        endr
        dc.w    NOOP,$00c2
CopMarksB:
        dc.w    (K_MARKS_B_LINE<<8)|$07,$fffe
        dc.w    NOOP,$00c3
        rept    K_MARKS_B_N
        dc.w    NOOP,$00c0
        endr
        dc.w    NOOP,$00c4
CopCop2H:
        dc.w    COP2LC,0
CopCop2L:
        dc.w    COP2LC+2,0
        dc.w    (K_COP2_LINE<<8)|$07,$fffe
CopJump:
        dc.w    COPJMP2,0
CopperListEnd:

Cop2List:
        dc.w    NOOP,$00d1
        dc.w    COLOR00,$0000
        dc.w    $ffff,$fffe
Cop2ListEnd:

ImageEnd:
