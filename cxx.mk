# cxx.mk -- programs that use floating point, the math library, and C++.
# Included by the Makefile. See docs/CXX.md.
#
#   FP_PROGS    C programs (user/<name>.c) built with the FP registers allowed
#               and linked with libm.a and the "fp" build of the C library
#   CXX_PROGS   C++17 programs (user/<name>.cpp), linked with libc++,
#               libc++abi, libm.a and the same C library. Only with WITH_CXX=1 (see below).

# ---- the C library once more, with floating point ----------------------------
# The same sources as $(USER_LIB) without -mgeneral-regs-only. That is what a
# program needs whose own code passes doubles around: printf("%f") can take
# them only if printf itself may touch the FP registers, and strtod() can
# only exist there. Integer-only programs keep using $(USER_LIB) unchanged.
FP_CFLAGS   := $(filter-out -mgeneral-regs-only,$(USER_CFLAGS))
USER_LIB_FP := $(patsubst user/lib/%.c,$(O)/user/libfp/%.o,$(wildcard user/lib/*.c))

$(O)/user/libfp/%.o: user/lib/%.c $(USER_DEPS)
	@mkdir -p $(O)/user/libfp
	@echo "  USER $< (fp)"
	@$(CC) $(FP_CFLAGS) -c $< -o $@

# ---- libm.a: musl's math library (third_party/musl-math, MIT) ----------------
MUSL_MATH   := third_party/musl-math
LIBM_SRCS   := $(wildcard $(MUSL_MATH)/src/math/*.c $(MUSL_MATH)/src/fenv/*.c) $(MUSL_MATH)/src/fenv/fenv.s
LIBM_OBJS   := $(patsubst $(MUSL_MATH)/src/%,$(O)/libm/%.o,$(LIBM_SRCS))
# musl's own flags for its math code (ISO C: no a*b+c contracted into one
# fused operation, which its error bounds do not allow for); its warnings
# are not ours to fix
LIBM_CFLAGS := $(TARGET) -mcpu=cortex-a72 -ffreestanding -fno-builtin -nostdlib -fno-stack-protector \
               -fno-pic -O2 -g -std=c99 -frounding-math -fno-strict-aliasing -ffp-contract=off -w \
               -I$(MUSL_MATH)/nsk -I$(MUSL_MATH)/src/math -Iuser/include -Iinclude -include features.h

$(O)/libm/%.o: $(MUSL_MATH)/src/% user/include/math.h user/include/fenv.h
	@mkdir -p $(dir $@)
	@$(CC) $(LIBM_CFLAGS) -c $< -o $@

$(O)/user/libm.a: $(LIBM_OBJS)
	@mkdir -p $(O)/user
	@echo "  AR   libm.a (musl math)"
	@rm -f $@ && llvm-ar rcs $@ $(LIBM_OBJS)

# ---- C programs with floating point --------------------------------------------
FP_PROGS    := mathtest
FP_BINS     := $(patsubst %,$(O)/user/%,$(FP_PROGS))
USER_BINS   += $(FP_BINS)

$(FP_BINS): $(O)/user/%: user/%.c $(USER_LIB_FP) $(O)/user/libm.a user/user.ld $(USER_DEPS)
	@echo "  USER $< (with libm)"
	@$(CC) $(FP_CFLAGS) -c $< -o $@.o
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $@.o $(USER_LIB_FP) $(O)/user/libm.a

# ---- C++ ---------------------------------------------------------------------
# libc++ and libc++abi are built from LLVM's sources, which are fetched (not
# kept in this tree): WITH_CXX=1 fetches them if they are not there; after that
# C++ is built whenever they are.
LIBCXX_VER  := 18.1.8
LIBCXX      := build/libcxx-$(LIBCXX_VER)
WITH_CXX    ?= $(if $(wildcard $(LIBCXX)/.fetched),1,0)
CLANGXX     ?= clang++

ifeq ($(WITH_CXX),1)
CXX_PROGS   := cxxtest
CXX_BINS    := $(patsubst %,$(O)/user/%,$(CXX_PROGS))
USER_BINS   += $(CXX_BINS)

$(LIBCXX)/.fetched: tools/get-libcxx.sh
	@tools/get-libcxx.sh $(LIBCXX)

# The header search order: our __config_site, the generated
# __assertion_handler, libc++, and then the C library's headers.
CXX_INC     := -nostdinc++ -isystem user/cxx/include -isystem $(O)/cxx/include \
               -isystem $(LIBCXX)/libcxx/include \
               -isystem user/include -isystem include
CXX_BASE    := $(TARGET) -mcpu=cortex-a72 -nostdlib -fno-stack-protector -fno-pic \
               -fno-exceptions -fno-rtti -fno-unwind-tables -fno-asynchronous-unwind-tables \
               -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer \
               -ffunction-sections -fdata-sections -O2 -g $(CXX_INC)
# for programs: C++17, our warnings
CXXFLAGS    := $(CXX_BASE) -std=c++17 -Wall -Wextra
# for the library itself, as LLVM's own build does it
LIBCXX_FLAGS    := $(CXX_BASE) -std=c++23 -w -D_LIBCPP_BUILDING_LIBRARY -DLIBCXX_BUILDING_LIBCXXABI \
                   -D_LIBCPP_HAS_NO_PRAGMA_SYSTEM_HEADER \
                   -I$(LIBCXX)/libcxx/src -I$(LIBCXX)/libcxxabi/include
# libc++abi implements RTTI, so it is compiled with it; programs do not use it
LIBCXXABI_FLAGS := $(filter-out -fno-rtti,$(CXX_BASE)) -std=c++23 -w -D_LIBCXXABI_BUILDING_LIBRARY \
                   -D_LIBCPP_BUILDING_LIBRARY -DHAVE___CXA_THREAD_ATEXIT_IMPL \
                   -DLIBCXXABI_NON_DEMANGLING_TERMINATE -D_LIBCPP_HAS_NO_PRAGMA_SYSTEM_HEADER \
                   -I$(LIBCXX)/libcxxabi/include -I$(LIBCXX)/libcxx/src

# Not built: the streams and locales (ios, iostream, ostream, fstream,
# strstream, locale, regex, print), filesystem, time zones (tz, tzdb_list),
# random_device (random), and new.cpp, whose operators libc++abi defines.
LIBCXX_NAMES := algorithm any atomic barrier bind call_once charconv chrono condition_variable \
                condition_variable_destructor error_category exception functional future hash \
                legacy_pointer_safety memory memory_resource mutex mutex_destructor new_handler \
                new_helpers optional random_shuffle shared_mutex stdexcept string system_error \
                thread typeinfo valarray variant vector verbose_abort \
                ryu/d2fixed ryu/d2s ryu/f2s
# Not built: exceptions (cxa_exception, cxa_personality) and the demangler.
LIBCXXABI_NAMES := cxa_aux_runtime cxa_default_handlers cxa_exception_storage cxa_guard \
                cxa_handlers cxa_noexception cxa_thread_atexit cxa_vector cxa_virtual \
                stdlib_exception stdlib_new_delete stdlib_stdexcept stdlib_typeinfo \
                abort_message fallback_malloc private_typeinfo
LIBCXX_OBJS    := $(patsubst %,$(O)/cxx/libcxx/%.o,$(LIBCXX_NAMES))
LIBCXXABI_OBJS := $(patsubst %,$(O)/cxx/libcxxabi/%.o,$(LIBCXXABI_NAMES))
CXX_HDRS    := $(O)/cxx/include/__assertion_handler user/cxx/include/__config_site $(USER_DEPS)

$(O)/cxx/include/__assertion_handler: $(LIBCXX)/.fetched
	@mkdir -p $(dir $@)
	@cp $(LIBCXX)/libcxx/vendor/llvm/default_assertion_handler.in $@

$(O)/cxx/libcxx/%.o: $(LIBCXX)/.fetched $(CXX_HDRS)
	@mkdir -p $(dir $@)
	@echo "  CXX  libc++ $*"
	@$(CLANGXX) $(LIBCXX_FLAGS) -c $(LIBCXX)/libcxx/src/$*.cpp -o $@

$(O)/cxx/libcxxabi/%.o: $(LIBCXX)/.fetched $(CXX_HDRS)
	@mkdir -p $(dir $@)
	@echo "  CXX  libc++abi $*"
	@$(CLANGXX) $(LIBCXXABI_FLAGS) -c $(LIBCXX)/libcxxabi/src/$*.cpp -o $@

$(O)/user/libc++.a: $(LIBCXX_OBJS)
	@mkdir -p $(O)/user
	@echo "  AR   libc++.a"
	@rm -f $@ && llvm-ar rcs $@ $(LIBCXX_OBJS)

$(O)/user/libc++abi.a: $(LIBCXXABI_OBJS)
	@mkdir -p $(O)/user
	@echo "  AR   libc++abi.a"
	@rm -f $@ && llvm-ar rcs $@ $(LIBCXXABI_OBJS)

# user/<name>.cpp -> $(O)/user/<name>. What is not used is left out
# (--gc-sections): the libraries are compiled a function to a section.
# A program that ends up with an unwinder or a throw in it is refused.
CXX_LIBS    := $(O)/user/libc++.a $(O)/user/libc++abi.a $(O)/user/libm.a
$(O)/user/%: user/%.cpp $(CXX_LIBS) $(USER_LIB_FP) user/user.ld $(CXX_HDRS)
	@echo "  CXX  $<"
	@$(CLANGXX) $(CXXFLAGS) -c $< -o $@.o
	@$(LD) -nostdlib -z max-page-size=4096 --gc-sections -T user/user.ld -o $@ $@.o \
	    --start-group $(CXX_LIBS) --end-group $(USER_LIB_FP)
	@if llvm-nm $@ | grep -E ' (_Unwind_|__gxx_personality|__cxa_throw|__cxa_begin_catch)'; then \
	    echo "$@: exception handling was linked in (see above)"; rm -f $@; exit 1; fi
endif
