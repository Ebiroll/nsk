# NSK first, Armbian second. U-Boot runs this as /boot/boot.scr on the card.
#   NSK starts if /boot/nsk.bin exists. To boot Linux again: rename or delete nsk.bin.
#   The original Armbian script is kept next to this one as /boot/boot.scr.armbian.
# Make boot.scr from this file with: tools/mkscr.py sdcard/rock5b/boot.cmd boot.scr

test -n "${distro_bootpart}" || setenv distro_bootpart 1
test -n "${nsk_dir}" || setenv nsk_dir /boot
test -n "${nsk_dtb}" || setenv nsk_dtb ${nsk_dir}/dtb/rockchip/rk3588-rock-5b.dtb
setenv nsk_at ${devtype} ${devnum}:${distro_bootpart}

if test -e ${nsk_at} ${nsk_dir}/nsk.bin; then
    echo "NSK: loading ${nsk_dir}/nsk.bin from ${nsk_at}"
    # bring PCIe up for the Ethernet chip (NSK relies on what U-Boot leaves, as on the Pi 5)
    pci enum
    pci header 01.00.00
    if load ${nsk_at} 0x400000 ${nsk_dir}/nsk.bin && load ${nsk_at} 0x12000000 ${nsk_dtb}; then
        booti 0x400000 - 0x12000000
    fi
    echo "NSK: could not start, going on with Linux"
fi

# Linux, as before
if load ${nsk_at} 0x9000000 ${nsk_dir}/boot.scr.armbian; then
    source 0x9000000
else
    echo "no ${nsk_dir}/boot.scr.armbian: nothing more to boot"
fi
