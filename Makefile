# nsk -- build with:  make BOARD=virt | virt3 | rpi4 | rpi5 | rock5b | beagley   (default: virt)
# Toolchain: clang + ld.lld (any recent LLVM). For GCC set
#   CC=aarch64-none-elf-gcc LD=aarch64-none-elf-ld OBJCOPY=aarch64-none-elf-objcopy TARGET=

BOARD   ?= virt
ifeq ($(BOARD),esp32s31)
include src/rv32/build.mk
else
# FP_STRICT=1: only threads created with NSK_THREAD_FPU may use FP/SIMD
FP_STRICT ?= 0
TARGET  ?= --target=aarch64-none-elf
CC      ?= clang
LD      ?= ld.lld
OBJCOPY ?= llvm-objcopy

ifeq ($(origin CC),default)
CC := clang
endif
ifeq ($(origin LD),default)
LD := ld.lld
endif

LOAD_ADDR_virt := 0x40080000
LOAD_ADDR_virt3 := 0x40080000
LOAD_ADDR_rpi4 := 0x80000
LOAD_ADDR_rpi5 := 0x200000
LOAD_ADDR_rock5b := 0x400000
LOAD_ADDR_beagley := 0x82000000
IMG_rpi4       := kernel8.img
IMG_rpi5       := kernel_2712.img
IMG_virt       := nsk.bin
IMG_virt3      := nsk.bin
IMG_rock5b     := nsk.bin
IMG_beagley    := nsk.bin

LOAD_ADDR := $(LOAD_ADDR_$(BOARD))
ifeq ($(LOAD_ADDR),)
$(error unknown BOARD '$(BOARD)', use virt, virt3, rpi4, rpi5, rock5b or beagley)
endif

# TRACE=0 builds a kernel without the event trace (nsktrace.h): no rings,
# no hooks. It goes to a directory of its own.
TRACE ?= 1
O := build/$(BOARD)$(if $(filter 1,$(FP_STRICT)),-strict)$(if $(filter 0,$(TRACE)),-notrace)

CFLAGS := $(TARGET) -mcpu=cortex-a72 -ffreestanding -fno-builtin -nostdlib \
          -fno-stack-protector -fno-pic -mgeneral-regs-only -mstrict-align \
          -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer \
          -O2 -g -Wall -Wextra -std=gnu11 \
          -Iinclude -include boards/$(BOARD).h -DBOARD_$(BOARD) -DFP_STRICT=$(FP_STRICT) \
          -DBUILD_DIR='"$(O)"' $(if $(filter 0,$(TRACE)),,-DNSK_TRACE=1)
ASFLAGS := $(TARGET) -mcpu=cortex-a72 -g -Iinclude -include boards/$(BOARD).h

SRCS := src/boot.S src/vectors.S src/main.c src/smp.c src/kernel.c src/uart.c src/gic.c \
        src/timer.c src/kprintf.c src/lib.c src/fpu.S src/kmalloc.c \
        src/ifs.c src/ifs_blob.S src/mmu.c src/proc.c src/trace.c \
        apps/init.c apps/unit.c apps/ifs_server.c apps/fptest.c
OBJS := $(patsubst %,$(O)/%.o,$(SRCS))

all: $(O)/nsk.elf $(O)/$(IMG_$(BOARD))

$(O)/%.S.o: %.S include/smp.h include/board.h boards/$(BOARD).h
	@mkdir -p $(dir $@)
	@echo "  AS  $<"
	@$(CC) $(ASFLAGS) -c $< -o $@

$(O)/%.c.o: %.c include/*.h boards/$(BOARD).h
	@mkdir -p $(dir $@)
	@echo "  CC  $<"
	@$(CC) $(CFLAGS) -c $< -o $@

# Programs that run at EL0, loaded from /proc/boot in the image filesystem.
# They may use only include/neutrino.h (kernel calls), not kernel functions.
USER_PROGS  := sh hello threads crash utest smptest devc-ser devtest kitty telnetd nettest board pdebug dumper fpbench relay probe rp1diag jtag gpio devusb gemstat io-usb devu-uvc wittypi devc-serusb gps nsk_fbdraw devu-kbd devthames devrocket net_run detect skeleton santa trace tracemark hello_tracemark diskbench memfill spiprobe
# rkboard is the ROCK 5B's board server: /dev/board, the shell's "clock"
ifeq ($(BOARD),rock5b)
USER_PROGS  += rkboard
endif
USER_BINS   := $(patsubst %,$(O)/user/%,$(USER_PROGS))
USER_LIB    := $(patsubst user/lib/%.c,$(O)/user/lib/%.o,$(wildcard user/lib/*.c))
USER_CFLAGS := $(TARGET) -mcpu=cortex-a72 -ffreestanding -fno-builtin -nostdlib \
               -fno-stack-protector -fno-pic -mgeneral-regs-only \
               -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer \
               -O2 -g -Wall -Wextra -std=gnu11 -Iuser/include -Iinclude
USER_DEPS   := $(wildcard user/include/*.h user/include/*/*.h) include/neutrino.h \
               include/iomsg.h include/sockmsg.h include/sync.h include/nskinfo.h

# io-net: the network process = our driver and glue (user/net) + lwIP
LWIP        := third_party/lwip/src
NET_SRCS    := $(wildcard user/net/*.c) $(wildcard $(LWIP)/core/*.c $(LWIP)/core/ipv4/*.c) \
               $(LWIP)/netif/ethernet.c
NET_OBJS    := $(patsubst %.c,$(O)/net/%.o,$(NET_SRCS))
NET_CFLAGS  := $(USER_CFLAGS) -Iuser/net -Iuser/wifi -I$(LWIP)/include
USER_BINS   += $(O)/user/io-net

# devb-sdmmc: the SD card as a file server = our driver (user/fs) + FatFs
FATFS       := third_party/fatfs
# the card controller: the Pi's SDHCI (sdhci.c), or the RK3588's DesignWare one (dwmmc.c)
ifeq ($(BOARD),rock5b)
FS_BOARD_SRCS := $(filter-out user/fs/sdhci.c user/fs/umass.c,$(wildcard user/fs/*.c))
else
FS_BOARD_SRCS := $(filter-out user/fs/dwmmc.c user/fs/umass.c,$(wildcard user/fs/*.c))
endif
FS_SRCS     := $(FS_BOARD_SRCS) $(FATFS)/ff.c $(FATFS)/ffunicode.c
FS_OBJS     := $(patsubst %.c,$(O)/fs/%.o,$(FS_SRCS))
FS_CFLAGS   := $(USER_CFLAGS) -Iuser/fs -I$(FATFS)
USER_BINS   += $(O)/user/devb-sdmmc

# devb-umass: a USB disk as a file server, /usb = the same file server over umass.c (through io-usb)
UMASS_SRCS  := $(filter-out user/fs/sdhci.c user/fs/dwmmc.c,$(wildcard user/fs/*.c)) $(FATFS)/ff.c $(FATFS)/ffunicode.c
UMASS_OBJS  := $(patsubst %.c,$(O)/umass/%.o,$(UMASS_SRCS))
UMASS_CFLAGS := $(FS_CFLAGS) -DMOUNT='"/usb"' -DFS_NAME='"devb-umass"' -DREAD_MAX=65536 -DWRITE_MAX=65536 -DDISK_SYNC
USER_BINS   += $(O)/user/devb-umass

# sshd: the remote shell over SSH = our protocol code (user/ssh) + TweetNaCl
NACL        := third_party/tweetnacl
SSH_SRCS    := $(wildcard user/ssh/*.c) $(NACL)/tweetnacl.c
SSH_OBJS    := $(patsubst %.c,$(O)/ssh/%.o,$(SSH_SRCS))
SSH_CFLAGS  := $(USER_CFLAGS) -Iuser/ssh -I$(NACL)
USER_BINS   += $(O)/user/sshd

# i2c-rp1 and spi-rp1 (Pi 5): a hardware driver each, linked with the part
# that has main() and the resource manager: QNX's i2c-master library, and
# io-spi of QNX's SPI framework
I2C_OBJS    := $(O)/user/i2c/master.o $(O)/user/i2c/rp1.o
SPI_OBJS    := $(O)/user/spi/io-spi.o $(O)/user/spi/rp1.o
SPI4_OBJS   := $(O)/user/spi/io-spi.o $(O)/user/spi/bcm2835.o
USER_BINS   += $(O)/user/i2c-rp1 $(O)/user/spi-rp1 $(O)/user/spi-bcm2835

# Wi-Fi (Pi 5): the CYW43455's driver (user/wifi), linked into io-net and
# into wifi-test, which tries the chip on its own
WL_OBJS     := $(O)/user/wifi/wl_sdio.o $(O)/user/wifi/sdhc.o $(O)/user/wifi/bwfm_chip.o
USER_BINS   += $(O)/user/wifi-test

# wsd: a WebSocket server (user/ws, a C port of MengRao/websocket)
WS_OBJS     := $(O)/ws/ws.o $(O)/ws/wsd.o
USER_BINS   += $(O)/user/wsd

# webrtc: only with WEBRTC=1, as its sources are fetched (user/webrtc/webrtc.mk)
ifeq ($(WEBRTC),1)
include user/webrtc/webrtc.mk
endif

# libctest: tests from musl's libc-test suite against our C library. Only
# with LIBCTEST=1: the suite (MIT licence) is fetched into build/, not kept
# here. See user/libctest.c.
ifeq ($(LIBCTEST),1)
LT          := build/libc-test
LT_REV      := 63e36e934e8f2bedf645303a90b64098e2af6c8f
LT_TESTS    ?= functional/string functional/string_memcpy functional/string_memset \
               functional/string_strchr functional/string_strcspn functional/string_strstr \
               functional/strtol functional/qsort functional/clock_gettime functional/udiv \
               functional/tls_init functional/tls_local_exec regression/malloc-0
LT_NAMES    := $(subst -,_,$(notdir $(LT_TESTS)))
LT_OBJS     := $(patsubst %,$(O)/lt/%.o,$(notdir $(LT_TESTS)))
USER_BINS   += $(O)/user/libctest

$(LT)/README:
	@echo "  GET libc-test"
	@rm -rf $(LT) && git clone -q https://repo.or.cz/libc-test.git $(LT) && git -C $(LT) checkout -q $(LT_REV)

$(O)/lt/lt_list.h: Makefile
	@mkdir -p $(O)/lt
	@for n in $(LT_NAMES); do echo "T($$n)"; done > $@

$(O)/lt/%.o: $(LT)/README $(USER_DEPS)
	@mkdir -p $(O)/lt
	@echo "  TEST $*"
	@$(CC) $(USER_CFLAGS) -w -I$(LT)/src/common -Dmain=lt_$(subst -,_,$*) \
	    -c $(firstword $(wildcard $(LT)/src/functional/$*.c $(LT)/src/regression/$*.c)) -o $@

$(O)/lt/common_rand.o: $(LT)/README
	@mkdir -p $(O)/lt
	@$(CC) $(USER_CFLAGS) -w -I$(LT)/src/common -c $(LT)/src/common/rand.c -o $@
LT_OBJS += $(O)/lt/common_rand.o

$(O)/user/libctest: user/libctest.c $(O)/lt/lt_list.h $(LT_OBJS) $(USER_LIB) user/user.ld
	@mkdir -p $(O)/user
	@echo "  USER libctest (musl libc-test)"
	@$(CC) $(USER_CFLAGS) -I$(O)/lt -c user/libctest.c -o $@.o
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $@.o $(LT_OBJS) $(USER_LIB)
endif

# floating-point programs, the math library and C++: mathtest, cxxtest
include cxx.mk
# Rockchip's RKNN runtime loaded into an NSK program: user/solib, rknn_load
include rknn.mk
include a121.mk

# Image filesystem: packed from the ifs/ directory, or given with IFS=path
# (for example an image made by QNX's own mkifs).
IFS ?= $(O)/nsk.ifs
# The C7x DSP firmware for devthames (j722s-c71_0-fw, j722s-c71_1-fw: built
# from thames-firmware with TI's compiler) goes into the image as
# /lib/firmware when a directory holding it is given, or is named firmware/.
THAMES_FW ?= $(wildcard firmware)
# Models and input files for net_run go into the image as /lib/models when a
# directory holding them is given, or is named models/.
NN_MODELS ?= $(wildcard models)
# The list of programs is a prerequisite too, so that the image is packed
# again when a program leaves it (LIBCTEST=1 turned off again).
IFS_LIST := $(O)/ifs.list
$(shell mkdir -p $(O); echo "$(USER_BINS)" | cmp -s - $(IFS_LIST) || echo "$(USER_BINS)" > $(IFS_LIST))
# Each program's "#ifdef __USAGE" text goes into a .usage section, for the
# shell's "use" (tools/usage.py).
# /etc/init.sh, the boot script, is the board's own: boards/<board>.init.sh.
$(O)/nsk.ifs: tools/mkifs.py tools/usage.py $(shell find ifs) boards/$(BOARD).init.sh $(USER_BINS) $(IFS_LIST)
	@rm -rf $(O)/ifsroot && cp -a ifs $(O)/ifsroot && mkdir -p $(O)/usage
	@cp boards/$(BOARD).init.sh $(O)/ifsroot/etc/init.sh
	@if [ -n "$(NN_MODELS)" ]; then mkdir -p $(O)/ifsroot/lib/models && \
	    cp $(NN_MODELS)/* $(O)/ifsroot/lib/models/ && echo "  NN   $(NN_MODELS) -> /lib/models"; fi
	@if [ -n "$(THAMES_FW)" ]; then mkdir -p $(O)/ifsroot/lib/firmware && \
	    cp $(THAMES_FW)/j722s-c71_*-fw $(O)/ifsroot/lib/firmware/ && echo "  FW   $(THAMES_FW) -> /lib/firmware"; fi
	@$(RKNN_IFS_CMD)
	@for f in $(USER_BINS); do n=$$(basename $$f); \
	    if python3 tools/usage.py $$n $(O)/usage/$$n; then \
	        $(OBJCOPY) --strip-debug --add-section .usage=$(O)/usage/$$n \
	            --set-section-flags .usage=noload,readonly $$f $(O)/ifsroot/proc/boot/$$n; \
	    else $(OBJCOPY) --strip-debug $$f $(O)/ifsroot/proc/boot/$$n; fi; done
	@python3 tools/mkifs.py -n -o $@ $(O)/ifsroot

$(O)/user/i2c/%.o: user/i2c/%.c $(USER_DEPS)
	@mkdir -p $(dir $@)
	@echo "  USER $<"
	@$(CC) $(USER_CFLAGS) -c $< -o $@

$(O)/user/spi/%.o: user/spi/%.c $(USER_DEPS)
	@mkdir -p $(dir $@)
	@echo "  USER $<"
	@$(CC) $(USER_CFLAGS) -c $< -o $@

$(O)/user/wifi/%.o: user/wifi/%.c $(USER_DEPS) $(wildcard user/wifi/*.h)
	@mkdir -p $(dir $@)
	@echo "  USER $<"
	@$(CC) $(USER_CFLAGS) -Wno-unused-parameter -Wno-sign-compare -c $< -o $@

$(O)/user/wifi-test: $(O)/user/wifi/wifi-test.o $(WL_OBJS) $(USER_LIB) user/user.ld
	@echo "  USER wifi-test"
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $(O)/user/wifi/wifi-test.o $(WL_OBJS) $(USER_LIB)

$(O)/user/i2c-rp1: $(I2C_OBJS) $(USER_LIB) user/user.ld
	@echo "  USER i2c-rp1 (with i2c-master)"
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $(I2C_OBJS) $(USER_LIB)

$(O)/user/spi-rp1: $(SPI_OBJS) $(USER_LIB) user/user.ld
	@echo "  USER spi-rp1 (with io-spi)"
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $(SPI_OBJS) $(USER_LIB)

$(O)/user/spi-bcm2835: $(SPI4_OBJS) $(USER_LIB) user/user.ld
	@echo "  USER spi-bcm2835 (with io-spi)"
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $(SPI4_OBJS) $(USER_LIB)

$(O)/user/lib/%.o: user/lib/%.c $(USER_DEPS)
	@mkdir -p $(O)/user/lib
	@echo "  USER $<"
	@$(CC) $(USER_CFLAGS) -c $< -o $@

$(O)/net/third_party/%.o: third_party/%.c user/net/lwipopts.h user/net/arch/cc.h
	@mkdir -p $(dir $@)
	@$(CC) $(NET_CFLAGS) -w -c $< -o $@

$(O)/net/user/net/%.o: user/net/%.c $(wildcard user/net/*.h) $(USER_DEPS)
	@mkdir -p $(dir $@)
	@echo "  USER $<"
	@$(CC) $(NET_CFLAGS) -c $< -o $@

$(O)/fs/third_party/%.o: third_party/%.c user/fs/ffconf.h
	@mkdir -p $(dir $@)
	@$(CC) $(FS_CFLAGS) -w -c $< -o $@

$(O)/fs/user/fs/%.o: user/fs/%.c $(wildcard user/fs/*.h) $(USER_DEPS)
	@mkdir -p $(dir $@)
	@echo "  USER $<"
	@$(CC) $(FS_CFLAGS) -c $< -o $@

$(O)/umass/third_party/%.o: third_party/%.c user/fs/ffconf.h
	@mkdir -p $(dir $@)
	@$(CC) $(UMASS_CFLAGS) -w -c $< -o $@

$(O)/umass/user/fs/%.o: user/fs/%.c $(wildcard user/fs/*.h) $(USER_DEPS)
	@mkdir -p $(dir $@)
	@echo "  USER $< (devb-umass)"
	@$(CC) $(UMASS_CFLAGS) -c $< -o $@

$(O)/user/devb-umass: $(UMASS_OBJS) $(USER_LIB) user/user.ld
	@mkdir -p $(O)/user
	@echo "  USER devb-umass (with FatFs)"
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $(UMASS_OBJS) $(USER_LIB)

$(O)/user/devb-sdmmc: $(FS_OBJS) $(USER_LIB) user/user.ld
	@mkdir -p $(O)/user
	@echo "  USER devb-sdmmc (with FatFs)"
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $(FS_OBJS) $(USER_LIB)

$(O)/ssh/third_party/%.o: third_party/%.c
	@mkdir -p $(dir $@)
	@$(CC) $(SSH_CFLAGS) -w -c $< -o $@

$(O)/ssh/user/ssh/%.o: user/ssh/%.c $(wildcard user/ssh/*.h) $(USER_DEPS)
	@mkdir -p $(dir $@)
	@echo "  USER $<"
	@$(CC) $(SSH_CFLAGS) -c $< -o $@

$(O)/user/sshd: $(SSH_OBJS) $(USER_LIB) user/user.ld
	@mkdir -p $(O)/user
	@echo "  USER sshd (with TweetNaCl)"
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $(SSH_OBJS) $(USER_LIB)

$(O)/ws/ws.o: user/ws/ws.c user/ws/ws.h $(USER_DEPS)
	@mkdir -p $(O)/ws
	@echo "  CC $<"
	@$(CC) $(USER_CFLAGS) -Iuser/ws -c $< -o $@
$(O)/ws/wsd.o: user/wsd.c user/ws/ws.h $(USER_DEPS)
	@mkdir -p $(O)/ws
	@echo "  CC $<"
	@$(CC) $(USER_CFLAGS) -Iuser/ws -c $< -o $@
$(O)/user/wsd: $(WS_OBJS) $(USER_LIB) user/user.ld
	@mkdir -p $(O)/user
	@echo "  USER wsd"
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $(WS_OBJS) $(USER_LIB)

$(O)/user/io-net: $(NET_OBJS) $(WL_OBJS) $(USER_LIB) user/user.ld
	@mkdir -p $(O)/user
	@echo "  USER io-net (with lwIP and the Wi-Fi driver)"
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $(NET_OBJS) $(WL_OBJS) $(USER_LIB)

# net_run runs TensorFlow Lite models with user/nn, which computes scales in
# floating point: built with the FP registers allowed, as fpbench below.
NN_CFLAGS := $(filter-out -mgeneral-regs-only,$(USER_CFLAGS)) -Iuser
# user/nn/rocket: the RK3588's NPU as a delegate (net_run --use_npu), with
# Mesa's rocket compiler in user/nn/rocket/mesa.
ROCKET_SRCS := user/nn/rocket/rocket.c $(addprefix user/nn/rocket/mesa/,rkt_ml.c rkt_coefs.c rkt_task.c rkt_regcmd.c)
ROCKET_OBJS := $(patsubst user/%.c,$(O)/user/%.o,$(ROCKET_SRCS))
ROCKET_HDRS := $(wildcard user/nn/rocket/*.h user/nn/rocket/mesa/*.h user/nn/rocket/mesa/*/*.h)
ROCKET_CFLAGS := $(NN_CFLAGS) -Iuser/nn/rocket/mesa -Wno-sign-compare -Wno-unused-parameter -Wno-unused-but-set-variable -Wno-unused-variable
$(O)/user/nn/rocket/%.o: user/nn/rocket/%.c $(ROCKET_HDRS) user/nn/nn.h $(USER_DEPS)
	@mkdir -p $(dir $@)
	@echo "  USER $<"
	@$(CC) $(ROCKET_CFLAGS) -c $< -o $@
$(O)/user/net_run: user/net_run.c user/nn/nn.c user/nn/nn.h user/nn/nn_float.h $(ROCKET_OBJS) $(USER_LIB) user/user.ld $(USER_DEPS)
	@mkdir -p $(O)/user/nn
	@echo "  USER net_run (with user/nn)"
	@$(CC) $(NN_CFLAGS) -c user/net_run.c -o $@.o
	@$(CC) $(NN_CFLAGS) -c user/nn/nn.c -o $(O)/user/nn/nn.o
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $@.o $(O)/user/nn/nn.o $(ROCKET_OBJS) $(USER_LIB)
# detect: an SSD model on a USB camera's pictures, with the same libraries
$(O)/user/detect: user/detect.c user/campic.h user/nn/nn.c user/nn/nn.h user/nn/nn_float.h $(ROCKET_OBJS) $(USER_LIB) user/user.ld $(USER_DEPS) $(O)/user/net_run
	@echo "  USER detect (with user/nn)"
	@$(CC) $(NN_CFLAGS) -c user/detect.c -o $@.o
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $@.o $(O)/user/nn/nn.o $(ROCKET_OBJS) $(USER_LIB)
# skeleton: a float pose model on the same pictures; the CPU only
$(O)/user/skeleton: user/skeleton.c user/pose.h user/campic.h user/nn/nn.c user/nn/nn.h user/nn/nn_float.h $(USER_LIB) user/user.ld $(USER_DEPS) $(O)/user/net_run
	@echo "  USER skeleton (with user/nn)"
	@$(CC) $(NN_CFLAGS) -c user/skeleton.c -o $@.o
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $@.o $(O)/user/nn/nn.o $(USER_LIB)
$(O)/user/devrocket: USER_CFLAGS += -Iuser
$(O)/user/devrocket: user/nn/rocket/rocket_power.h user/nn/rocket/rocket_msg.h
# santa: skeleton with hats
$(O)/user/santa: user/santa.c user/skeleton.c user/pose.h user/campic.h user/nn/nn.c user/nn/nn.h user/nn/nn_float.h $(USER_LIB) user/user.ld $(USER_DEPS) $(O)/user/net_run
	@echo "  USER santa (with user/nn)"
	@$(CC) $(NN_CFLAGS) -c user/santa.c -o $@.o
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $@.o $(O)/user/nn/nn.o $(USER_LIB)
$(O)/user/devrocket: USER_CFLAGS += -Iuser
$(O)/user/devrocket: user/nn/rocket/rocket_power.h user/nn/rocket/rocket_msg.h

# The same for this PC, to compare with TensorFlow: tools/net_run_check.py.
# There --use_npu is a dry run: Mesa's compiler runs, the tasks do nothing.
host-net_run:
	@mkdir -p build/host
	cc -O2 -Wall -Wextra -DNN_HOST -Iuser -Iuser/nn/rocket/mesa -Wno-sign-compare -Wno-unused-parameter \
	   -Wno-unused-but-set-variable -Wno-unused-variable -o build/host/net_run user/net_run.c user/nn/nn.c $(ROCKET_SRCS)

# fpbench measures floating point and SIMD: the one program built to use them
$(O)/user/fpbench: USER_CFLAGS := $(filter-out -mgeneral-regs-only -ffreestanding,$(USER_CFLAGS)) -ffreestanding

# jtag and gpio are built per board: they see the board header
$(O)/user/jtag $(O)/user/gpio: USER_CFLAGS += -include boards/$(BOARD).h -DBOARD_$(BOARD)
$(O)/user/jtag $(O)/user/gpio: boards/$(BOARD).h user/header40.h user/fbfont.h

# io-usb is devusb.c, the controller code, with a server around it
$(O)/user/io-usb: user/devusb.c

$(O)/user/%: user/%.c $(USER_LIB) user/user.ld $(USER_DEPS)
	@echo "  USER $<"
	@$(CC) $(USER_CFLAGS) -c $< -o $@.o
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $@.o $(USER_LIB)
$(O)/src/ifs_blob.S.o: ASFLAGS += -DIFS_FILE='"$(IFS)"'
$(O)/src/ifs_blob.S.o: $(IFS)

# The one file that is allowed to use FP/SIMD registers
$(O)/apps/fptest.c.o: CFLAGS := $(filter-out -mgeneral-regs-only,$(CFLAGS))

$(O)/nsk.elf: $(OBJS) linker.ld
	@$(LD) -nostdlib --defsym=LOAD_ADDR=$(LOAD_ADDR) --defsym=KERNEL_BASE=0xFFFFFF8000000000 -T linker.ld -o $@ $(OBJS)
	@echo "built $@ for $(BOARD), load address $(LOAD_ADDR)"

$(O)/$(IMG_$(BOARD)): $(O)/nsk.elf
	@$(OBJCOPY) -O binary $< $@
	@echo "image $@"

# Everything that goes on the SD card's FAT partition, in $(O)/sdcard.
# The image is called nsk-<board>.img there, so that it does not replace the
# Linux kernel8.img / kernel_2712.img of a card that holds Raspberry Pi OS.
# The firmware files come from github.com/raspberrypi/firmware (fetched once
# into build/firmware). See "Booting on real hardware" in README.md.
FW_TAG   ?= 1.20260915
FW_URL   := https://raw.githubusercontent.com/raspberrypi/firmware/$(FW_TAG)/boot
FW_DIR   := build/firmware/$(FW_TAG)
FW_rpi4  := start4.elf fixup4.dat bcm2711-rpi-4-b.dtb overlays/disable-bt.dtbo
FW_rpi5  := bcm2712-rpi-5-b.dtb
FW_FILES := $(addprefix $(FW_DIR)/,$(FW_$(BOARD)))

$(FW_DIR)/%:
	@mkdir -p $(dir $@)
	@echo "  GET $*"
	@curl -fsSL -o $@.part $(FW_URL)/$* && mv $@.part $@

sdcard: all $(FW_FILES)
	@test -f sdcard/$(BOARD)/config.txt || { echo "no SD card files for BOARD=$(BOARD)"; exit 1; }
	@rm -rf $(O)/sdcard && mkdir -p $(O)/sdcard
	@cp sdcard/$(BOARD)/config.txt $(O)/sdcard/
	@cp $(O)/$(IMG_$(BOARD)) $(O)/sdcard/nsk-$(BOARD).img
	@cd $(FW_DIR) && cp --parents $(FW_$(BOARD)) $(CURDIR)/$(O)/sdcard/
	@echo "SD card files for $(BOARD) (copy all of them to a FAT32 partition):"
	@cd $(O)/sdcard && find . -type f | sort | sed 's|^\./|  |'

run: all
	./run.sh $(BOARD)

debug: all
	./run.sh $(BOARD) gdb

clean:
	rm -rf build

.PHONY: all run debug clean sdcard host-net_run
endif
