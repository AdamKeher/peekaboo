; Bootblock for the debugger target: claims $ORIGIN..$80000, reads the image that follows the
; bootblock on the disk into ORIGIN and jumps to it. build.py assembles this with -Fbin and
; passes ORIGIN, ALLOC_BYTES and IMAGE_BYTES (whole sectors), then writes the checksum.
;
; Called by the Kickstart strap with a1 = the trackdisk IOStdReq and a6 = ExecBase.

        org     0

        dc.b    'DOS',0
        dc.l    0                       ; checksum, filled in by build.py
        dc.l    880                     ; root block

BootEntry:
        move.l  a1,a5
        move.l  #ALLOC_BYTES,d0
        lea     ORIGIN,a1
        jsr     -204(a6)                ; AllocAbs: the image, its buffers and its stack
        tst.l   d0
        beq.s   .fail
        move.l  a5,a1
        move.w  #2,28(a1)               ; io_Command = CMD_READ
        move.l  #IMAGE_BYTES,36(a1)     ; io_Length
        move.l  #ORIGIN,40(a1)          ; io_Data
        move.l  #1024,44(a1)            ; io_Offset: the first sector after the bootblock
        jsr     -456(a6)                ; DoIO
        move.l  a5,a1
        tst.b   31(a1)                  ; io_Error
        bne.s   .fail
        move.w  #9,28(a1)               ; TD_MOTOR
        clr.l   36(a1)                  ; off
        jsr     -456(a6)                ; DoIO
        jmp     ORIGIN
.fail:
        move.w  #$0f00,$dff180          ; red: no memory at ORIGIN, or the read failed
        bra.s   .fail
