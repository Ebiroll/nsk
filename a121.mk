# a121.mk -- Acconeer's A121 radar sensor library (RSS) in NSK programs.
# Included by the Makefile after rknn.mk. See docs/A121.md.
#
# Acconeer's SDK is not in this tree: its libraries are closed and come
# from developer.acconeer.com after a login. tools/get-a121.sh unpacks the
# aarch64 SDK ("RPi XE121 A121", 1.14.0 or later) into build/a121: lib/,
# include/ and source/. Without it nothing here is built.
#
#   A121_PROGS  SDK examples (build/a121/source/examples/getting_started/<name>.c), each a program
#               a121_<name without "example_">: a121_bring_up, a121_service...
#   user/a121/a121_nsk.c   the SDK's integration layer for NSK (SPI through
#               io-spi, the ENABLE and INTERRUPT pins, time, memory, log)
A121_DIR   ?= build/a121
A121_PROGS ?= example_bring_up example_service example_detector_distance example_detector_presence
ifneq ($(wildcard $(A121_DIR)/lib/libacconeer_a121.a),)
A121_NAMES := $(patsubst example_%,a121_%,$(A121_PROGS))
A121_BINS  := $(patsubst %,$(O)/user/%,$(A121_NAMES))
USER_BINS  += $(A121_BINS)
A121_LIBS  := $(A121_DIR)/lib/libacc_detector_distance_a121.a $(A121_DIR)/lib/libacc_detector_presence_a121.a \
              $(A121_DIR)/lib/libacconeer_a121.a
# The example's entry (app_main, acconeer_main or main, by SDK) becomes a121_app_main
A121_CFLAGS := $(FP_CFLAGS) -Iuser/a121 -I$(A121_DIR)/include -Dapp_main=a121_app_main -Dacconeer_main=a121_app_main \
               -Wno-error -w
$(O)/user/a121/a121_nsk.o: user/a121/a121_nsk.c user/a121/complex.h $(USER_DEPS)
	@mkdir -p $(O)/user/a121
	@echo "  USER $< (fp)"
	@$(CC) $(FP_CFLAGS) -DBOARD_$(BOARD) -I$(A121_DIR)/include -c $< -o $@
$(A121_BINS): $(O)/user/a121_%: $(A121_DIR)/source/examples/getting_started/example_%.c $(O)/user/a121/a121_nsk.o $(A121_LIBS) \
              $(USER_LIB_FP) $(O)/user/libm.a user/user.ld $(USER_DEPS)
	@echo "  USER $< (Acconeer A121)"
	@$(CC) $(A121_CFLAGS) -Dmain=a121_app_main -c $< -o $@.o
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $@.o $(O)/user/a121/a121_nsk.o \
	    --start-group $(A121_LIBS) $(USER_LIB_FP) $(O)/user/libm.a --end-group
# Programs of NSK's own that call the library (user/<name>.c; entry a121_app_main)
A121_OWN      := a121_iq radar_distance radar_motion radar_presence
A121_OWN_BINS := $(patsubst %,$(O)/user/%,$(A121_OWN))
USER_BINS     += $(A121_OWN_BINS)
$(A121_OWN_BINS): $(O)/user/%: user/%.c user/a121/canvas.h $(O)/user/a121/a121_nsk.o $(A121_LIBS) \
              $(USER_LIB_FP) $(O)/user/libm.a user/user.ld $(USER_DEPS)
	@echo "  USER $< (Acconeer A121)"
	@$(CC) $(FP_CFLAGS) -Iuser -Iuser/a121 -I$(A121_DIR)/include -c $< -o $@.o
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $@.o $(O)/user/a121/a121_nsk.o \
	    --start-group $(A121_LIBS) $(USER_LIB_FP) $(O)/user/libm.a --end-group
endif
