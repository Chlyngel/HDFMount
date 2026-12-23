/*
 * hdfdev_entry.S - 68000 entry & Exec vector stubs for resident hdfmount.device
 *
 * _entry_install MUST remain at offset 0 of .text so hunk_loader can invoke
 * the start of Hunk 0 directly as:
 *   struct HDFDevBase *install_fn(struct ExecBase *sysBase);
 */

    .text
    .even

    .globl _entry_install
    .globl _vec_open
    .globl _vec_close
    .globl _vec_expunge
    .globl _vec_extfunc
    .globl _vec_beginio
    .globl _vec_abortio
    .globl _server_proc_entry

/* Offset 0: C-callable install entry point: install(SysBase) */
_entry_install:
    movem.l %d2-%d7/%a2-%a6,-(%sp)
    /* 11 saved longs (44 bytes) + 4-byte return address = 48(%sp) */
    move.l  48(%sp),-(%sp)
    jsr     _c_hdfdev_install
    addq.l  #4,%sp
    movem.l (%sp)+,%d2-%d7/%a2-%a6
    rts

/* Exec Open(a6=devBase, a1=ior, d0=unitNum, d1=flags) */
_vec_open:
    movem.l %d2-%d7/%a2-%a6,-(%sp)
    move.l  %d1,-(%sp)
    move.l  %d0,-(%sp)
    move.l  %a1,-(%sp)
    move.l  %a6,-(%sp)
    jsr     _c_dev_open
    lea     16(%sp),%sp
    movem.l (%sp)+,%d2-%d7/%a2-%a6
    rts

/* Exec Close(a6=devBase, a1=ior) */
_vec_close:
    movem.l %d2-%d7/%a2-%a6,-(%sp)
    move.l  %a1,-(%sp)
    move.l  %a6,-(%sp)
    jsr     _c_dev_close
    addq.l  #8,%sp
    movem.l (%sp)+,%d2-%d7/%a2-%a6
    rts

/* Exec Expunge(a6=devBase) - resident driver stays in memory */
_vec_expunge:
    moveq   #0,%d0
    rts

/* Exec ExtFunc() */
_vec_extfunc:
    moveq   #0,%d0
    rts

/* Exec BeginIO(a6=devBase, a1=ior) */
_vec_beginio:
    movem.l %d2-%d7/%a2-%a6,-(%sp)
    move.l  %a1,-(%sp)
    move.l  %a6,-(%sp)
    jsr     _c_dev_beginio
    addq.l  #8,%sp
    movem.l (%sp)+,%d2-%d7/%a2-%a6
    rts

/* Exec AbortIO(a6=devBase, a1=ior) */
_vec_abortio:
    movem.l %d2-%d7/%a2-%a6,-(%sp)
    move.l  %a1,-(%sp)
    move.l  %a6,-(%sp)
    jsr     _c_dev_abortio
    addq.l  #8,%sp
    movem.l (%sp)+,%d2-%d7/%a2-%a6
    rts

/* DOS worker process entry point for CreateNewProc(NP_Entry, ...) */
_server_proc_entry:
    movem.l %d2-%d7/%a2-%a6,-(%sp)
    jsr     _c_server_main
    movem.l (%sp)+,%d2-%d7/%a2-%a6
    moveq   #0,%d0
    rts
