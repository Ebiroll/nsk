# gdb-multiarch -x gdbinit build/<board>/nsk.elf
# The kernel is linked in the upper half and starts with the MMU off, so
# use hardware breakpoints: software ones cannot be written until the
# kernel's addresses exist.
set architecture aarch64
target remote :1234
hbreak kmain
hbreak exc_kernel
continue
