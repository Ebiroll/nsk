#!/bin/sh
# Run nsk in QEMU.  usage: ./run.sh [virt|virt3|rpi4|rpi5|beagley] [gdb]
#   virt3: virt with a GICv3, entered at EL2 (EL2=0: at EL1)
#   QEMU=/path/to/qemu-system-aarch64 ./run.sh rpi5
#   PCAP=genet.pcap ./run.sh rpi4      (Pi 4: capture network traffic)
#   SD=sd.img ./run.sh rpi4            (Pi 4: an SD card image, see tools/mksd.sh)
#   ICOUNT=1 ./run.sh virt             (deterministic 1 GHz virtual clock, see below)
# The raw image (with its arm64 Image header) is loaded with the Linux boot
# protocol: QEMU passes the DTB in x0 and hands the GIC to the non-secure
# world, as the Pi firmware does. KERNEL=build/<board>/nsk.elf overrides.
# With "gdb", QEMU waits for a debugger on :1234 (see gdbinit).
# Quit QEMU with Ctrl-A x.
BOARD=${1:-virt}
QEMU=${QEMU:-qemu-system-aarch64}
ELF=build/$BOARD/nsk.elf
case "$BOARD" in
  virt) IMG=build/virt/nsk.bin ;;
  virt3) IMG=build/virt3/nsk.bin ;;
  beagley) IMG=build/beagley/nsk.bin ;;
  rpi4) IMG=build/rpi4/kernel8.img ;;
  rpi5) IMG=build/rpi5/kernel_2712.img ;;
esac
make -s BOARD=$BOARD >/dev/null || exit 1

case "$BOARD" in
  virt) MACHINE="-M virt,gic-version=2 -cpu cortex-a72 -m ${MEM:-512M} -smp ${SMP:-4}" ;;
  beagley) # the QEMU fork's beagley-ai machine (hw/arm/beagley_ai.c): QEMU=/path/to/qemu-system-aarch64
         MACHINE="-M beagley-ai -m 1G -smp ${SMP:-4}" ;;
  virt3) V=",virtualization=on"; [ "$EL2" = 0 ] && V=""
         MACHINE="-M virt,gic-version=3$V -cpu cortex-a72 -m ${MEM:-512M} -smp ${SMP:-4}" ;;
  rpi4) MACHINE="-M raspi4b"
        # Ethernet on QEMU's user network. The terminal on guest port 23 is
        # reachable as localhost:$NET_PORT (NET_PORT=0: no port forwarding).
        NET_PORT=${NET_PORT:-2323}
        if [ "$NET_PORT" != 0 ]; then
          # The next port up reaches guest port 2300, where tools/netupdate.py sends
          # files, the one after that port 2345, the gdb server (pdebug), and the
          # next one port 22, sshd, and the one after that port 1234, wsd.
          MACHINE="$MACHINE -nic user,id=genet,model=bcm2838-genet,hostfwd=tcp:127.0.0.1:$NET_PORT-:23,hostfwd=tcp:127.0.0.1:$((NET_PORT + 1))-:2300,hostfwd=tcp:127.0.0.1:$((NET_PORT + 2))-:2345,hostfwd=tcp:127.0.0.1:$((NET_PORT + 3))-:22,hostfwd=tcp:127.0.0.1:$((NET_PORT + 4))-:1234"
          echo "network terminal:  nc localhost $NET_PORT" >&2
          # PCAP=file: write every Ethernet frame to a capture for Wireshark.
          if [ -n "$PCAP" ]; then
            MACHINE="$MACHINE -object filter-dump,id=fdump1,netdev=genet,file=$PCAP"
            echo "packet capture:    $PCAP" >&2
          fi
        fi ;;
  rpi5) # pcie2-preinit: PCIe and the RP1 chip as the firmware leaves them with
        # pciex4_reset=0, which the Ethernet driver relies on.
        MACHINE="-M raspi5b,pcie2-preinit=on"
        NET_PORT=${NET_PORT:-2323}
        if [ "$NET_PORT" != 0 ]; then
          MACHINE="$MACHINE -nic user,id=gem,hostfwd=tcp:127.0.0.1:$NET_PORT-:23,hostfwd=tcp:127.0.0.1:$((NET_PORT + 1))-:2300,hostfwd=tcp:127.0.0.1:$((NET_PORT + 2))-:2345,hostfwd=tcp:127.0.0.1:$((NET_PORT + 3))-:22,hostfwd=tcp:127.0.0.1:$((NET_PORT + 4))-:1234"
          echo "network terminal:  nc localhost $NET_PORT" >&2
          if [ -n "$PCAP" ]; then
            MACHINE="$MACHINE -object filter-dump,id=fdump1,netdev=gem,file=$PCAP"
          fi
        fi ;;
  *) echo "unknown board $BOARD"; exit 1 ;;
esac

# SD=file: an SD card image (the fork attaches a drive called "sdcard" to
# the board's card slot).
if [ -n "$SD" ]; then
  if [ "$BOARD" = rpi5 ]; then              # raspi5b takes the card as -drive if=sd
    MACHINE="$MACHINE -drive if=sd,format=raw,file=$SD"
  else
    MACHINE="$MACHINE -drive id=sdcard,if=none,format=raw,file=$SD"
  fi
fi

# ICOUNT=1: time is counted in instructions (one per ns, a 1 GHz guest) and
# idle time is skipped, instead of following the host's clock. The timing
# self tests then do not depend on how busy the host is: use it on a host
# with fewer free cores than the guest has CPUs.
if [ "$ICOUNT" = 1 ]; then
  MACHINE="$MACHINE -icount shift=0,sleep=off"
fi

DBG=""
if [ "$2" = "gdb" ]; then
  DBG="-s -S"
  echo "QEMU waiting for gdb:  gdb-multiarch -x gdbinit $ELF"
fi

exec $QEMU $MACHINE -nographic -kernel "${KERNEL:-$IMG}" $DBG
