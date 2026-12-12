# rknn.mk -- Rockchip's RKNN runtime (librknnrt.so) in an NSK program.
# Included by the Makefile after cxx.mk. See docs/RKNN.md.
#
#   user/solib      a loader for aarch64 shared objects (solib.c), the C
#                   library a Linux/glibc library expects (glibc_*.c) and the
#                   NPU's device layer (rknpu_dev.c)
#   rknn_load       the program that loads the runtime and calls it; in
#                   every image. The runtime itself is not: its licence does
#                   not let it live in this tree. tools/get-rknn.sh fetches
#                   it into build/rknn, from where it is copied to an SD
#                   card as /sd/rknn.
#   RKNN_TEST=1     for QEMU, which has no SD card on the virt boards: put
#                   build/rknn/* (and RKNN_MODEL=<file.rknn>, as model.rknn)
#                   into the image file system as /lib/rknn, together with
#                   the loader's test library ehtest.so. 11 MiB more.

SOLIB_OBJS := $(patsubst user/solib/%.c,$(O)/user/solib/%.o,$(wildcard user/solib/*.c))
USER_BINS  += $(O)/user/rknn_load $(O)/user/devrknpu

# devrknpu: the NPU's driver for the runtime, next to devrocket (which is
# for net_run --use_npu and stays as it is). Built by the Makefile's rule
# for user programs.
$(O)/user/devrknpu: USER_CFLAGS += -Iuser
$(O)/user/devrknpu: user/nn/rocket/rocket_power.h user/nn/rocket/rocket_msg.h user/solib/rknpu_msg.h

# Loaded libraries use the FP registers: built like the FP_PROGS of cxx.mk.
$(O)/user/solib/%.o: user/solib/%.c user/solib/solib.h user/solib/glibc.h user/solib/rknpu_msg.h user/nn/rocket/rocket_msg.h $(USER_DEPS)
	@mkdir -p $(O)/user/solib
	@echo "  USER $< (fp)"
	@$(CC) $(FP_CFLAGS) -Iuser -c $< -o $@

# The two --defsym tell the loader where the program's TLS image is: what it
# writes there is what the kernel gives every new thread (solib.c).
SOLIB_LDFLAGS := '--defsym=__solib_tdata=ADDR(.tdata)' '--defsym=__solib_tdata_size=SIZEOF(.tdata)'
$(O)/user/rknn_load: user/rknn_load.c $(SOLIB_OBJS) $(USER_LIB_FP) $(O)/user/libm.a user/user.ld $(USER_DEPS)
	@echo "  USER $< (with user/solib)"
	@$(CC) $(FP_CFLAGS) -Iuser -c $< -o $@.o
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld $(SOLIB_LDFLAGS) -o $@ $@.o $(SOLIB_OBJS) \
	    $(USER_LIB_FP) $(O)/user/libm.a

# ---- programs of one's own that call the RKNN API ------------------------------
#   RKNN_PROGS      C programs (user/<name>.c)
#   RKNN_CXX_PROGS  C++17 programs (user/<name>.cpp), with libc++ (cxx.mk)
# They include Rockchip's rknn_api.h, which is not in this tree either:
# tools/get-rknn.sh puts it in build/rknn/include. Without it they are not
# built. user/solib/rknn_nsk.c makes the API's names functions of the program.
RKNN_DIR       ?= build/rknn
RKNN_PROGS     := rknn_demo santa_rknn
RKNN_CXX_PROGS := rknn_demo_cxx
ifneq ($(wildcard $(RKNN_DIR)/include/rknn_api.h),)
RKNN_BINS      := $(patsubst %,$(O)/user/%,$(RKNN_PROGS))
RKNN_CXX_BINS  := $(patsubst %,$(O)/user/%,$(RKNN_CXX_PROGS))
USER_BINS      += $(RKNN_BINS)
$(RKNN_BINS): $(O)/user/%: user/%.c $(SOLIB_OBJS) $(USER_LIB_FP) $(O)/user/libm.a user/user.ld $(USER_DEPS) user/solib/rknn_nsk.h
	@echo "  USER $< (with the RKNN API)"
	@$(CC) $(FP_CFLAGS) -Iuser -I$(RKNN_DIR)/include -c $< -o $@.o
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld $(SOLIB_LDFLAGS) -o $@ $@.o $(SOLIB_OBJS) \
	    $(USER_LIB_FP) $(O)/user/libm.a
$(O)/user/santa_rknn: user/skeleton.c user/pose.h user/campic.h
ifeq ($(WITH_CXX),1)
USER_BINS      += $(RKNN_CXX_BINS)
$(RKNN_CXX_BINS): $(O)/user/%: user/%.cpp $(SOLIB_OBJS) $(CXX_LIBS) $(USER_LIB_FP) user/user.ld $(CXX_HDRS) user/solib/rknn_nsk.h
	@echo "  CXX  $< (with the RKNN API)"
	@$(CLANGXX) $(CXXFLAGS) -Iuser -I$(RKNN_DIR)/include -c $< -o $@.o
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld $(SOLIB_LDFLAGS) -o $@ $@.o $(SOLIB_OBJS) \
	    --start-group $(CXX_LIBS) --end-group $(USER_LIB_FP)
endif
endif

# ---- RKNN_TEST=1: the libraries inside the image, for QEMU ---------------------
RKNN_TEST  ?= 0
RKNN_FILES := $(RKNN_DIR)/librknnrt.so $(RKNN_DIR)/libstdc++.so.6 $(RKNN_DIR)/libgcc_s.so.1
# the image is packed again when the setting changes
RKNN_STAMP := $(O)/rknn.stamp
$(shell mkdir -p $(O); echo "$(RKNN_TEST) $(RKNN_MODEL)" | cmp -s - $(RKNN_STAMP) || echo "$(RKNN_TEST) $(RKNN_MODEL)" > $(RKNN_STAMP))
$(O)/nsk.ifs: $(RKNN_STAMP)

ifeq ($(RKNN_TEST),1)
$(RKNN_FILES):
	@echo "$@ is not there: run tools/get-rknn.sh first (see docs/RKNN.md)"; exit 1

# A Linux shared library of our own, for the loader's test of exceptions and
# TLS: position independent, nothing linked in, libstdc++ found at run time.
$(O)/rknn/ehtest.so: user/solib/ehtest.cpp
	@mkdir -p $(O)/rknn
	@echo "  CXX  $< (a Linux shared library)"
	@$(CLANGXX) --target=aarch64-linux-gnu -mcpu=cortex-a72 -fPIC -O1 -fexceptions -frtti -nostdinc -nostdinc++ \
	    -fno-stack-protector -Wall -Wextra -c $< -o $(O)/rknn/ehtest.o
	@$(LD) -shared --eh-frame-hdr --hash-style=gnu -z max-page-size=4096 -soname ehtest.so -o $@ $(O)/rknn/ehtest.o

$(O)/nsk.ifs: $(RKNN_FILES) $(O)/rknn/ehtest.so $(RKNN_MODEL)
# run by the image's recipe in the Makefile, after the directory is set up
RKNN_IFS_CMD = mkdir -p $(O)/ifsroot/lib/rknn && cp $(RKNN_FILES) $(O)/rknn/ehtest.so $(O)/ifsroot/lib/rknn/ && \
               $(if $(RKNN_MODEL),cp $(RKNN_MODEL) $(O)/ifsroot/lib/rknn/model.rknn &&) \
               echo "  RKNN $(RKNN_DIR) -> /lib/rknn (RKNN_TEST=1: not for distribution)"
else
RKNN_IFS_CMD = true
endif
