/* Floating-point registers of a thread: struct fpctx in a0. The unit is
 * off in mstatus while a thread without such a context runs. The kernel
 * itself is built without floating point. */
.option arch, +f
.macro registers op
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
        \op f\n, 4*\n(a0)
    .endr
.endm

.section .text.rv_fp,"ax"
.global rv_fp_save
rv_fp_save:
    registers fsw
    frcsr t0
    sw t0, 128(a0)
    ret

.global rv_fp_restore
rv_fp_restore:
    li t0, 0x6000
    csrs mstatus, t0
    registers flw
    lw t0, 128(a0)
    fscsr t0
    ret

.global rv_fp_off
rv_fp_off:
    li t0, 0x6000
    csrc mstatus, t0
    ret
