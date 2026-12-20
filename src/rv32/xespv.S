/* S31 XespV 2.2, CPU1 only. Stock LLVM lacks these mnemonics.
 * Encodings follow Espressif binutils (esp-binutils-2_45, riscv-opc.h,
 * riscv.h). PIE uses compressed GPR numbers 2 and 3 for a0 and a1.
 * a0/a1 are aligned streams, a2 counts pairs of 128-bit vectors.
 * Only the pinned accelerator thread may use q0, q1 and XACC. */
.section .text.xespv,"ax"
.balign 4
.macro dot name, mac
.global \name
\name:
    csrwi 0x7f2, 1             /* PIE state = initial */
    .word 0x0000001b           /* esp.zero.xacc */
1:  .word 0x0311009f           /* esp.vld.128.ip q0, a0, 16 */
    .word 0x0311849f           /* esp.vld.128.ip q1, a1, 16 */
    .word \mac                /* esp.vmulas.<width>.xacc q0, q1 */
    addi a2, a2, -1
    bnez a2, 1b
    .word 0x84c0211b           /* esp.movx.r.xacc.l a0 */
    .word 0x8cc0219b           /* esp.movx.r.xacc.h a1 */
    csrwi 0x7f2, 0
    slli a1, a1, 24            /* sign extend XACC[39:32] */
    srai a1, a1, 24
    ret
.endm
dot rv_mac8,  0x06a1a01b
dot rv_mac16, 0x06a3a01b
