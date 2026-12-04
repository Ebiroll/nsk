/* The image filesystem, linked into the kernel. IFS_FILE comes from the
 * Makefile: by default build/<board>/nsk.ifs made by tools/mkifs.py from
 * the ifs/ directory, or any image given with  make IFS=path. */
    .section .rodata.ifs, "a"
    .balign 16
    .global __ifs_start
__ifs_start:
    .incbin IFS_FILE
    .global __ifs_end
__ifs_end:
    .balign 16
