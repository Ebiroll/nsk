KIT ?= mosaico
ifneq ($(words $(KIT)),1)
$(error Expected one S31 kit name)
endif
ifneq ($(KIT),$(notdir $(KIT)))
$(error Expected a kit name from boards/s31)
endif
OUT := build/$(BOARD)$(if $(filter-out mosaico,$(KIT)),-$(KIT))
S31_LINKER := lld
ifeq ($(AI_DEMO),1)
OUT := $(OUT)-ai
endif
# Also io-net, the network process with Espressif's Wi-Fi driver, in flash
ifeq ($(WIFI),1)
ifeq ($(AI_DEMO),1)
$(error AI_DEMO=1 and WIFI=1 do not fit in the on-chip memory together)
endif
OUT := $(OUT)-wifi
endif
# Also the name and passphrase of a network, which the system joins as it
# starts: WIFI_SSID and WIFI_PASSWORD, in the clear in /etc/wifi.conf
ifeq ($(WIFI_JOIN),1)
ifneq ($(WIFI),1)
$(error WIFI_JOIN=1 needs WIFI=1)
endif
OUT := $(OUT)-join
endif
WIFI_SSID ?= myssid
WIFI_PASSWORD ?= mypassword
export WIFI_SSID WIFI_PASSWORD
WIFI_CONF := $(if $(filter 1,$(WIFI_JOIN)),$(OUT)/wifi.conf)
PROFILE := boards/s31/$(KIT).h
FAT := third_party/fatfs
IFS ?= $(OUT)/nsk.ifs
TOOLS := build/s31-tools
ESPTOOL ?= $(or $(wildcard $(TOOLS)/env/bin/esptool),esptool)
ESP32SIM ?= $(or $(wildcard $(TOOLS)/esp32sim),esp32sim)
ESP_EMU ?= $(or $(wildcard $(TOOLS)/esp-emu),esp-emu)
PSRAM_MB ?= 16
ROM ?= $(wildcard $(TOOLS)/esp32s31_rev0_rom.elf)
SIM_FLAGS ?= --no-jit
SRC := src/kernel.c src/ifs.c src/ifs_blob.S $(FAT)/ff.c $(FAT)/ffunicode.c src/lib.c src/kmalloc.c src/kprintf.c $(wildcard src/rv32/*.c) src/rv32/start.S src/rv32/xespv.S src/rv32/fpu.S
FLAGS := --target=riscv32-none-elf -march=rv32imac_zicsr -mabi=ilp32 -msmall-data-limit=0 \
         -ffreestanding -nostdlib -Os -g -Wall -ffunction-sections -fdata-sections \
         -Iinclude -Iuser/fs -I$(FAT) -idirafter user/include -include boards/esp32s31.h \
         -include $(PROFILE) -DIFS_FILE='"$(IFS)"'
ifeq ($(WIFI),1)
FLAGS += -DNSK_WIFI
endif
.PHONY: all clean run test test-esp-emu test-both test-sizes
all: $(OUT)/nsk.bin
ifeq ($(AI_DEMO),1)
include ai-tools/runtime.mk
endif

# Programs, linked for the start of PSRAM. The image gets them without
# symbols. The .elf files are for gdb. Add your own with APPS=path/to/name.c
PROGRAMS := user/rv32/demo.c user/threads.c $(APPS)
ifeq ($(WIFI),1)
PROGRAMS += user/rv32/get.c
endif
PROGRAM_NAMES := $(notdir $(basename $(PROGRAMS)))
USER_FLAGS := --target=riscv32-none-elf -march=rv32imac_zicsr -mabi=ilp32 -msmall-data-limit=0 \
              -ffreestanding -std=gnu11 -g -Wall -ffunction-sections -fdata-sections -Iuser/include -Iinclude
USER_LIB := $(patsubst %,$(OUT)/user/lib/%.o,atexit crt0 malloc posix pthread scanf stdio string strtod time unistd div64)
# The socket calls are a library of their own, as on QNX: -lsocket. They are
# messages to io-net (include/sockmsg.h); a program that uses none carries none.
LIBSOCKET := $(OUT)/user/lib/libsocket.a
vpath %.c $(sort $(dir $(PROGRAMS)))
.PHONY: programs
.SECONDARY: $(USER_LIB) $(LIBSOCKET) $(PROGRAM_NAMES:%=$(OUT)/user/%.elf)
programs: $(PROGRAM_NAMES:%=$(OUT)/user/%)

$(OUT)/user/lib/%.o: user/lib/%.c $(wildcard user/include/*.h user/include/*/*.h include/*.h)
	@mkdir -p $(@D)
	@clang $(USER_FLAGS) -Os -c $< -o $@
$(OUT)/user/lib/%.o: user/rv32/%.c
	@mkdir -p $(@D)
	@clang $(USER_FLAGS) -Os -c $< -o $@
$(LIBSOCKET): $(OUT)/user/lib/socket.o $(OUT)/user/lib/net.o
	@rm -f $@
	@llvm-ar rcs $@ $^
$(OUT)/user/%.elf: %.c $(USER_LIB) $(LIBSOCKET) user/rv32/user.ld
	@mkdir -p $(@D)
	clang -fuse-ld=lld $(USER_FLAGS) -Og -nostdlib -Wl,--gc-sections,--no-relax,-z,max-page-size=16,-T,user/rv32/user.ld \
	    $< $(USER_LIB) -L$(OUT)/user/lib -lsocket -o $@
$(OUT)/user/%: $(OUT)/user/%.elf
	@llvm-strip -o $@ $<

ifeq ($(WIFI),1)
include wifi-tools/io-net.mk
endif

# Written again only when the network changes. The values come from the
# environment, so that the shell does not read their characters.
.PHONY: wifi-conf-check
$(OUT)/wifi.conf: wifi-conf-check
	@mkdir -p $(OUT)
	@{ printf 'ssid=%s\n' "$$WIFI_SSID"; [ -z "$$WIFI_PASSWORD" ] || printf 'psk=%s\n' "$$WIFI_PASSWORD"; } >$@.new
	@if cmp -s $@.new $@; then rm $@.new; else mv $@.new $@; fi

# /etc/init.sh, the commands run as the system starts, is the kit's own:
# boards/s31/<kit>.init.sh, if the kit has one.
INIT_SH := $(wildcard boards/s31/$(KIT).init.sh)

$(OUT)/nsk.ifs: tools/mkifs.py $(shell find ifs -print) $(PROGRAM_NAMES:%=$(OUT)/user/%) src/rv32/build.mk $(WIFI_CONF) $(INIT_SH)
	@mkdir -p $(OUT)/ifs
	@rm -rf -- "$(OUT)/ifs/proc/boot"
	@rm -f -- "$(OUT)/ifs/etc/init.sh"
	cp -r ifs/. $(OUT)/ifs
	cp $(PROGRAM_NAMES:%=$(OUT)/user/%) $(OUT)/ifs/proc/boot
	$(if $(WIFI_CONF),@cp $(WIFI_CONF) $(OUT)/ifs/etc/wifi.conf)
	$(if $(INIT_SH),@cp $(INIT_SH) $(OUT)/ifs/etc/init.sh)
	python3 tools/mkifs.py -n -a 4 -o $@ $(OUT)/ifs

$(OUT)/esp32sim.elf: FLAGS += -DESP32SIM_RAW_PSRAM
$(OUT)/nsk.elf $(OUT)/esp32sim.elf: $(SRC) $(IFS) $(PROFILE) user/fbfont.h user/fs/ffconf.h $(FAT)/ff.h $(FAT)/diskio.h $(wildcard include/*.h) boards/esp32s31.h src/rv32/build.mk src/rv32/link.ld
	mkdir -p $(OUT)
	clang -fuse-ld=$(S31_LINKER) $(FLAGS) -Wl,--gc-sections,--no-relax,-T,src/rv32/link.ld $(SRC) -o $@
	llvm-size $@
$(OUT)/%.bin: $(OUT)/%.elf
	$(ESPTOOL) --chip esp32s31 elf2image -o $@ $<
# io-net goes to NET_FLASH. The flash size in the header is the least for it.
IO_NET := $(if $(filter 1,$(WIFI)),build/wifi/io-net)
$(OUT)/flash.bin: $(OUT)/nsk.bin $(IO_NET)
	$(ESPTOOL) --chip esp32s31 merge-bin $(if $(IO_NET),--flash-size 4MB) -o $@ 0x2000 $< $(if $(IO_NET),0x100000 $(IO_NET))

EMU_ARGS = --chip esp32s31 --firmware $(OUT)/flash.bin --console uart0 \
           --psram-size $(if $(filter 0,$(PSRAM_MB)),0,$(PSRAM_MB)M)
EMU_NET = $(if $(filter 1,$(WIFI)),--net user --wifi-ssid "$(WIFI_SSID)" --wifi-password "$(WIFI_PASSWORD)")
run: $(OUT)/flash.bin
	$(ESP_EMU) $(EMU_ARGS) $(EMU_NET) $(if $(SD_IMAGE),--sd $(SD_IMAGE)) $(if $(DEBUG_PORT),--uart1-tcp 127.0.0.1:$(DEBUG_PORT))

test-both: test test-esp-emu test-keys test-run test-debug

test-sizes:
	@set -e; for mb in 0 4 8 16 32 64; do \
	    $(MAKE) BOARD=esp32s31 test-esp-emu PSRAM_MB=$$mb; \
	done

test-esp-emu: $(OUT)/flash.bin
	$(ESP_EMU) $(EMU_ARGS) --timeout 2s \
	    --inject-on 'nsk> ' --inject 'cat /etc/issue\nls /dev\nwrite /dev/ser1 serial-ok\naccel\nsend hello\nbench\nuse write\nps\nuptime\n' --exit-on ' ms' \
	    >$(OUT)/esp-emu.log 2>&1 || { cat $(OUT)/esp-emu.log; exit 1; }
	@cat $(OUT)/esp-emu.log
	@test "$$(grep -c '^Welcome to NSK' $(OUT)/esp-emu.log)" -eq 2
	@grep -q '^serial-ok' $(OUT)/esp-emu.log
	@grep -q '^/dev/null' $(OUT)/esp-emu.log
	@grep -q '^PSRAM $(PSRAM_MB) MiB' $(OUT)/esp-emu.log
	@grep -q '^2 CPUs online, shared memory OK' $(OUT)/esp-emu.log
	@grep -q '^NSK ESP32-S31 PASS' $(OUT)/esp-emu.log
	@grep -q 'monitor .*RUNNING' $(OUT)/esp-emu.log
	@grep -q '^reply (5): HELLO' $(OUT)/esp-emu.log
	@grep -Eq '^[0-9]+ ns per MsgSend round trip' $(OUT)/esp-emu.log
	@grep -q 'echo-server .*RECEIVE' $(OUT)/esp-emu.log
	@grep -q '^  write /dev/ser1 hello' $(OUT)/esp-emu.log
	@grep -q '^Dual-core accelerator clients OK' $(OUT)/esp-emu.log
	@test "$$(grep -c '^CPU1 XespV INT8 dense and INT16 DSP OK' $(OUT)/esp-emu.log)" -eq 2
	@grep -Eq '^uptime [0-9]+ ms' $(OUT)/esp-emu.log
	@! grep -Eq 'FAIL|^trap |stack overflow' $(OUT)/esp-emu.log

# Recall, stop at both ends, ignore other keys, then edit a recalled line.
.PHONY: test-keys
test-keys: $(OUT)/flash.bin
	@$(ESP_EMU) $(EMU_ARGS) --timeout 3s --inject-on 'nsk> ' --inject "$$(cat src/rv32/keys.txt)" \
	    --exit-on 'uptime ' >$(OUT)/keys.log 2>&1 || { cat $(OUT)/keys.log; exit 1; }
	@python3 tools/keyscheck.py $(OUT)/keys.log

# Programs: threads, a fault, several at the same address, memory given back.
.PHONY: test-run test-debug
test-run: $(OUT)/flash.bin
	@$(ESP_EMU) $(EMU_ARGS) --timeout 6s --inject-on 'nsk> ' \
	    --inject 'free\nrun\nrun demo\nrun threads\nrun demo crash\nrun nothing\nrun demo spin &\nslay demo\nrun demo\nfree\nuptime\n' \
	    --exit-on 'uptime ' >$(OUT)/run.log 2>&1 || { cat $(OUT)/run.log; exit 1; }
	@grep '^threads: counter 600 of 600, joins returned the right values' $(OUT)/run.log
	@grep '^\*\*\* load access fault .*address 00000000' $(OUT)/run.log
	@test "$$(grep -c '^demo: .* sum of squares 385' $(OUT)/run.log)" -eq 2
	@grep -q '^demo: ended by signal 11' $(OUT)/run.log
	@test "$$(grep '^heap .* free' $(OUT)/run.log | tail -2 | uniq | wc -l)" -eq 1

# The gdb server on UART1, with a real gdb that knows RISC-V.
test-debug: $(OUT)/flash.bin
	@python3 tools/s31debug.py $(OUT)/user $(OUT)/debug.log -- $(ESP_EMU) $(EMU_ARGS) --timeout 100s

# The same server on a TCP port of the Wi-Fi network, and its changes of port.
.PHONY: test-debug-tcp
ifeq ($(WIFI),1)
test-debug-tcp: $(OUT)/flash.bin
	@python3 tools/s31tcp.py $(OUT)/user $(OUT)/debug-tcp.log -- $(ESP_EMU) $(EMU_ARGS) --timeout 200s
else
test-debug-tcp:
	$(MAKE) BOARD=esp32s31 WIFI=1 test-debug-tcp
endif

test: $(OUT)/esp32sim.bin $(OUT)/nsk.bin
	$(ESP32SIM) --chip s31 --board mosaico --boot rom $(if $(ROM),--rom $(ROM)) \
	    --bootloader $< --elf $(OUT)/esp32sim.elf --console uart0 --max-seconds 1.15 \
	    --script src/rv32/test.script $(SIM_FLAGS) >$(OUT)/test.log 2>&1 || { cat $(OUT)/test.log; exit 1; }
	@cat $(OUT)/test.log
	@grep -q '^PSRAM 16 MiB' $(OUT)/test.log
	@grep -q '^2 CPUs online, shared memory OK' $(OUT)/test.log
	@test "$$(grep -c '^NSK ESP32-S31 PASS' $(OUT)/test.log)" = 1
	@grep -q 'monitor .*RUNNING' $(OUT)/test.log
	@grep -q '^demo: .* sum of squares 385' $(OUT)/test.log
	@grep -q '^Dual-core accelerator clients OK' $(OUT)/test.log
	@test "$$(grep -c '^CPU1 scalar fallback INT8 dense and INT16 DSP OK' $(OUT)/test.log)" -eq 2
	@grep -Eq '^uptime (99[0-9]|100[0-9]) ms' $(OUT)/test.log
	@! grep -Eq 'FAIL|^trap |stack overflow|[1-9][0-9]* (unmodelled peripheral registers|peripheral registers whose model refused)' $(OUT)/test.log

clean:
	rm -rf -- "$(OUT)"

.PHONY: test-sd sd-roundtrip test-panel report
test-sd:
	$(MAKE) BOARD=esp32s31 KIT=sdhost sd-roundtrip

sd-roundtrip: $(OUT)/flash.bin
	@set -e; tmp=$$(mktemp -d); trap 'rm -f "$$tmp/card.img"; rmdir "$$tmp"' EXIT; \
	mkfs.fat -C -F 32 "$$tmp/card.img" 65536; \
	free_clusters() { python3 -c 'import sys; f=open(sys.argv[1],"rb"); f.seek(512+488); print(int.from_bytes(f.read(4),"little"))' "$$tmp/card.img"; }; \
	before=$$(free_clusters); \
	$(ESP_EMU) $(EMU_ARGS) --sd "$$tmp/card.img,slot=0" --timeout 2s \
	    --inject-on 'nsk> ' --inject 'write /sd/check.txt fat-roundtrip\nuptime\n' \
	    --exit-on ' ms' >$(OUT)/write.log 2>&1; \
	grep -q '^SD mounted FAT32' $(OUT)/write.log; \
	test "$$(free_clusters)" -eq "$$((before - 1))"; \
	fsck.fat -n "$$tmp/card.img"; \
	$(ESP_EMU) $(EMU_ARGS) --sd "$$tmp/card.img,slot=0,ro" --timeout 2s \
	    --inject-on 'nsk> ' --inject 'ls /sd\ncat /sd/check.txt\nuptime\n' \
	    --exit-on ' ms' >$(OUT)/read.log 2>&1; \
	grep '^check.txt' $(OUT)/read.log; grep '^fat-roundtrip' $(OUT)/read.log

test-panel: $(OUT)/esp32sim.bin
	$(ESP32SIM) --chip s31 --board mosaico --boot rom $(if $(ROM),--rom $(ROM)) \
	    --bootloader $< --console uart0 --max-seconds 1.2 --wifi ssid=nsk-test \
	    --script src/rv32/panel.script --tft-png $(OUT)/panel.png >$(OUT)/panel.log 2>&1
	@grep 'Wi-Fi associated with nsk-test' $(OUT)/panel.log
	@grep 'ARP reply from 10.0.2.2' $(OUT)/panel.log
	@grep 'CO5300 3 RAMWR, 691200 pixels.*0 transactions dropped' $(OUT)/panel.log

report: test-esp-emu
	@grep '^free SRAM' $(OUT)/esp-emu.log
	@mib=$$(awk '$$2=="FLASH_MIB" {print $$3}' $(PROFILE)); size=$$(wc -c <$(OUT)/nsk.bin); \
	echo "ROM image $$size bytes"; \
	if test -n "$$mib"; then echo "NOR bytes beyond image $$((mib * 1048576 - 8192 - size))"; fi

.PHONY: test-ai
test-ai:
	$(MAKE) BOARD=esp32s31 AI_DEMO=1 digits-test

# Microphone and camera module, with synthetic input through esp-emu's I2S and
# DVP models. The I2C devices are register files, not codec or sensor models.
MIC_ARGS = --i2c-dev 0:0x19,reg=0xfd=0x83,reg=0xfe=0x11 --i2s-wav-in
CAM_ARGS = --camera-frames $(OUT)/ramp.uyvy --camera-format uyvy --camera-size 640x480
OV3640 := 1:0x3c,width=2,reg=0x300A=0x36,reg=0x300B=0x4C
SC101IOT := 1:0x68,reg=0xf7=0xda,reg=0xf8=0x4a
LEVEL := peak 8000, rms 56[0-9][0-9], mean -?[0-3], overruns 0
.PHONY: test-media test-mic test-mic-sim test-ov3640 test-sc101iot test-no-media
test-media: test-mic test-mic-sim test-ov3640 test-sc101iot test-no-media

$(OUT)/tone.wav: tools/s31media.py
	mkdir -p $(OUT)
	python3 $< tone $@
$(OUT)/ramp.uyvy: tools/s31media.py
	mkdir -p $(OUT)
	python3 $< ramp $@

test-mic: $(OUT)/flash.bin $(OUT)/tone.wav
	@$(ESP_EMU) $(EMU_ARGS) --timeout 6s --inject-on 'nsk> ' --inject 'mic\nmic 2\nuptime\n' \
	    --exit-on 'uptime ' $(MIC_ARGS) $(OUT)/tone.wav >$(OUT)/mic.log 2>&1 || { cat $(OUT)/mic.log; exit 1; }
	@grep '^mic ' $(OUT)/mic.log
	@grep -Eq '^mic 16000 samples in (9[89][0-9]|10[01][0-9]) ms, $(LEVEL)' $(OUT)/mic.log
	@grep -Eq '^mic 32000 samples in (19[89][0-9]|20[01][0-9]) ms, $(LEVEL)' $(OUT)/mic.log

# esp32sim has its own ES8311 and board model.
test-mic-sim: $(OUT)/esp32sim.bin $(OUT)/tone.wav
	@$(ESP32SIM) --chip s31 --board mosaico --boot rom $(if $(ROM),--rom $(ROM)) --bootloader $< \
	    --console uart0 --max-seconds 2.0 --mic-wav $(OUT)/tone.wav --script src/rv32/mic.script \
	    >$(OUT)/mic-sim.log 2>&1 || { cat $(OUT)/mic-sim.log; exit 1; }
	@grep '^mic ' $(OUT)/mic-sim.log
	@grep -Eq '^mic 16000 samples in (9[89][0-9]|10[01][0-9]) ms, $(LEVEL)' $(OUT)/mic-sim.log

test-ov3640 test-sc101iot: test-%: $(OUT)/flash.bin $(OUT)/ramp.uyvy
	@$(ESP_EMU) $(EMU_ARGS) --timeout 12s --inject-on 'nsk> ' --inject 'camera 2\nuptime\n' \
	    --exit-on 'uptime ' --i2c-dev $(if $(filter ov3640,$*),$(OV3640),$(SC101IOT)) $(CAM_ARGS) \
	    --camera-fps $(if $(filter ov3640,$*),30,15) >$(OUT)/$*.log 2>&1 || { cat $(OUT)/$*.log; exit 1; }
	@grep -i '^camera $* 640x480 UYVY, 2 frames in .* luma 16..235 mean 125' $(OUT)/$*.log

test-no-media: $(OUT)/flash.bin
	@$(ESP_EMU) $(EMU_ARGS) --timeout 4s --inject-on 'nsk> ' --inject 'camera\nmic\nls /dev\nuptime\n' \
	    --exit-on 'uptime ' >$(OUT)/no-media.log 2>&1 || { cat $(OUT)/no-media.log; exit 1; }
	@grep '^No camera module' $(OUT)/no-media.log
	@grep '^ES8311 not found' $(OUT)/no-media.log

.PHONY: test-speech
test-speech:
	$(MAKE) BOARD=esp32s31 AI_DEMO=1 speech-test

# Espressif's Wi-Fi driver against esp-emu's access point: every kind of
# security, wrong passphrases, and a file from a web server on this host.
.PHONY: test-wifi
ifeq ($(WIFI),1)
WIFI_CASES := wpa3 wpa2 open wrong
test-wifi: $(WIFI_CASES:%=test-wifi-%)
$(WIFI_CASES:%=test-wifi-%): test-wifi-%: $(OUT)/flash.bin
	@python3 tools/s31wifi.py $* $(OUT)/wifi-$*.log -- $(ESP_EMU) $(EMU_ARGS)
else
test-wifi:
	$(MAKE) BOARD=esp32s31 WIFI=1 test-wifi
endif

# The network named in the image: joined before the first prompt.
.PHONY: test-wifi-auto
ifeq ($(WIFI)$(WIFI_JOIN),11)
test-wifi-auto: $(OUT)/flash.bin
	@python3 tools/s31wifi.py auto $(OUT)/wifi-auto.log -- $(ESP_EMU) $(EMU_ARGS)
else
test-wifi-auto:
	$(MAKE) BOARD=esp32s31 WIFI=1 WIFI_JOIN=1 WIFI_SSID=myssid WIFI_PASSWORD=mypassword test-wifi-auto
endif
