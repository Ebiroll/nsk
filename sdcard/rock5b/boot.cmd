# NSK over TFTP first, then NSK from the card, then Armbian. U-Boot runs this as /boot/boot.scr.
#   1. TFTP over a direct cable to the PC: static addresses, no DHCP. The board is
#      ${nsk_ip} (default 192.168.77.2), the PC ${nsk_server} (default 192.168.77.1);
#      it fetches ${nsk_tftp_file} (default nsk.bin).
#   2. Card: /boot/nsk.bin, if it exists.
#   3. Linux: the original Armbian script, kept as /boot/boot.scr.armbian.
#   The device tree always comes from the card.
#   Override at the U-Boot prompt (then `saveenv` if the environment is writable):
#     setenv nsk_server 192.168.77.1     TFTP server (the PC)
#     setenv nsk_ip 192.168.77.2         the board's own address
#     setenv nsk_tftp no                 skip the TFTP attempt
# Make boot.scr from this file with: tools/mkscr.py sdcard/rock5b/boot.cmd boot.scr

test -n "${distro_bootpart}" || setenv distro_bootpart 1
test -n "${nsk_dir}" || setenv nsk_dir /boot
test -n "${nsk_dtb}" || setenv nsk_dtb ${nsk_dir}/dtb/rockchip/rk3588-rock-5b.dtb
test -n "${nsk_server}" || setenv nsk_server 192.168.77.1
test -n "${nsk_ip}" || setenv nsk_ip 192.168.77.2
test -n "${nsk_tftp_file}" || setenv nsk_tftp_file nsk.bin
setenv nsk_at ${devtype} ${devnum}:${distro_bootpart}

# bring PCIe up for the Ethernet chip (U-Boot's network and NSK both need it)
pci enum
pci header 01.00.00

if load ${nsk_at} 0x12000000 ${nsk_dtb}; then
    # 1. TFTP
    if test "${nsk_tftp}" != "no"; then
        setenv netretry once
        setenv tftptimeout 2000
        setenv tftptimeoutcountmax 5
        setenv ipaddr ${nsk_ip}
        setenv netmask 255.255.255.0
        setenv serverip ${nsk_server}
        echo "NSK: trying TFTP ${nsk_server}:${nsk_tftp_file} as ${nsk_ip}"
        if tftpboot 0x400000 ${nsk_tftp_file}; then
            echo "NSK: booting the TFTP image"
            booti 0x400000 - 0x12000000
        fi
        echo "NSK: TFTP failed, trying the card"
    fi

    # 2. card
    if test -e ${nsk_at} ${nsk_dir}/nsk.bin; then
        echo "NSK: loading ${nsk_dir}/nsk.bin from ${nsk_at}"
        if load ${nsk_at} 0x400000 ${nsk_dir}/nsk.bin; then
            booti 0x400000 - 0x12000000
        fi
    fi
    echo "NSK: could not start, going on with Linux"
else
    echo "NSK: no device tree ${nsk_dtb}, going on with Linux"
fi

# 3. Linux, as before
if load ${nsk_at} 0x9000000 ${nsk_dir}/boot.scr.armbian; then
    source 0x9000000
else
    echo "no ${nsk_dir}/boot.scr.armbian: nothing more to boot"
fi
