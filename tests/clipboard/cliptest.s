; cliptest - the Amiga half of the clipboard sharing tests (next-ten #7, core 1.134.9).
;
; Run from a CLI (Kickstart 1.2 or later). Reads clipboard.device unit 0 and prints what it
; holds on the serial port - "CLIP:<the text>" for a FORM FTXT, "CLIP:" otherwise - then writes
; a small FORM ILBM there and prints "WROTE". Exec and the serial hardware only, so it runs
; before anything else is set up. tests/ClipboardSharingTest.cpp boots it from a Workbench's
; startup-sequence.
;
; Build (the checked-in binary is tests/clipboard/cliptest):
;   vasmm68k_mot -m68000 -Fhunkexe -kick1hunks -nosym -o tests/clipboard/cliptest tests/clipboard/cliptest.s

	section code,code

start:
	move.l	4.w,a6

	; a reply port, by hand (no amiga.lib)
	moveq	#-1,d0
	jsr	-330(a6)		; AllocSignal
	move.l	d0,d7
	bmi.w	fail
	sub.l	a1,a1
	jsr	-294(a6)		; FindTask
	lea	port(pc),a0
	move.b	#4,8(a0)		; ln_Type = NT_MSGPORT
	clr.b	14(a0)			; mp_Flags = PA_SIGNAL
	move.b	d7,15(a0)		; mp_SigBit
	move.l	d0,16(a0)		; mp_SigTask
	lea	20(a0),a1		; mp_MsgList
	lea	4(a1),a2
	move.l	a2,(a1)			; lh_Head = &lh_Tail
	clr.l	4(a1)			; lh_Tail
	move.l	a1,8(a1)		; lh_TailPred = &lh_Head

	lea	ioreq(pc),a1
	move.b	#7,8(a1)		; ln_Type = NT_REPLYMSG
	move.l	a0,14(a1)		; mn_ReplyPort
	move.w	#52,18(a1)		; mn_Length
	lea	clipname(pc),a0
	moveq	#0,d0			; unit 0
	moveq	#0,d1
	jsr	-444(a6)		; OpenDevice
	tst.l	d0
	bne.w	nodev

	; read the clip
	lea	ioreq(pc),a1
	move.w	#2,28(a1)		; CMD_READ
	clr.l	44(a1)			; io_Offset
	clr.l	48(a1)			; io_ClipID
	move.l	#1024,36(a1)		; io_Length
	lea	buf(pc),a0
	move.l	a0,40(a1)		; io_Data
	jsr	-456(a6)		; DoIO
	lea	ioreq(pc),a1
	move.l	32(a1),d6		; io_Actual
	beq.s	.read
.drain	; a read ends with one that returns nothing
	lea	ioreq(pc),a1
	move.w	#2,28(a1)
	move.l	#1024,36(a1)
	lea	buf2(pc),a0
	move.l	a0,40(a1)
	jsr	-456(a6)
	lea	ioreq(pc),a1
	tst.l	32(a1)
	bne.s	.drain
.read
	lea	clippre(pc),a0
	bsr.w	serputs
	cmp.l	#20,d6
	blt.s	.notext
	lea	buf(pc),a2
	cmp.l	#'FORM',(a2)
	bne.s	.notext
	cmp.l	#'FTXT',8(a2)
	bne.s	.notext
	cmp.l	#'CHRS',12(a2)
	bne.s	.notext
	move.l	16(a2),d5		; the text's length, as far as the read went
	move.l	d6,d4
	sub.l	#20,d4
	cmp.l	d4,d5
	ble.s	.lenok
	move.l	d4,d5
.lenok
	lea	20(a2),a3
.text
	subq.l	#1,d5
	bmi.s	.notext
	move.b	(a3)+,d0
	bsr.w	serput
	bra.s	.text
.notext
	lea	nl(pc),a0
	bsr.w	serputs

	; write the picture
	lea	ioreq(pc),a1
	move.w	#3,28(a1)		; CMD_WRITE
	clr.l	44(a1)
	clr.l	48(a1)
	move.l	#ilbm_end-ilbm,36(a1)
	lea	ilbm(pc),a0
	move.l	a0,40(a1)
	jsr	-456(a6)		; DoIO
	lea	ioreq(pc),a1
	move.w	#4,28(a1)		; CMD_UPDATE (io_ClipID is the write's)
	jsr	-456(a6)
	lea	wrote(pc),a0
	bsr.w	serputs

	lea	ioreq(pc),a1
	jsr	-450(a6)		; CloseDevice
	move.l	d7,d0
	jsr	-336(a6)		; FreeSignal
	moveq	#0,d0
	rts

nodev
	lea	nodevtext(pc),a0
	bsr.w	serputs
	move.l	d7,d0
	jsr	-336(a6)		; FreeSignal
fail
	moveq	#20,d0
	rts

; a0: a NUL-terminated string to the serial port
serputs
	move.b	(a0)+,d0
	beq.s	.done
	bsr.s	serput
	bra.s	serputs
.done
	rts

; d0.b: one character to the serial port, when it can take one
serput
	lea	$dff000,a1
.wait
	move.w	$18(a1),d1		; SERDATR
	btst	#13,d1			; TBE
	beq.s	.wait
	and.w	#$ff,d0
	or.w	#$100,d0		; the stop bit
	move.w	d0,$30(a1)		; SERDAT
	rts

clipname	dc.b	'clipboard.device',0
clippre		dc.b	'CLIP:',0
wrote		dc.b	'WROTE',10,0
nodevtext	dc.b	'NODEVICE',10,0
nl		dc.b	10,0

	cnop	0,4
; 16 x 2, two planes, 4-bit colours as the OCS has them. Row 0: eight red, eight green;
; row 1: sixteen blue.
ilbm
	dc.b	'FORM'
	dc.l	ilbm_end-ilbm-8
	dc.b	'ILBM'
	dc.b	'BMHD'
	dc.l	20
	dc.w	16,2,0,0		; w, h, x, y
	dc.b	2,0,0,0			; planes, masking, compression, pad
	dc.w	0			; transparent colour
	dc.b	10,11			; aspect
	dc.w	320,256			; page
	dc.b	'CMAP'
	dc.l	12
	dc.b	$00,$00,$00, $f0,$00,$00, $00,$f0,$00, $00,$00,$f0
	dc.b	'BODY'
	dc.l	8
	dc.w	$ff00,$00ff		; row 0: plane 0, plane 1
	dc.w	$ffff,$ffff		; row 1
ilbm_end

	cnop	0,4
port		ds.b	36
ioreq		ds.b	52
buf		ds.b	1024
buf2		ds.b	1024
