# Optional image inference build, separate from the normal SRAM image.
AI := build/ai
TFLM := $(AI)/esp-tflite-micro-131773e66a9860ae88a32bde952676af4615f338
MICRO := $(TFLM)/tensorflow/lite/micro
NN := third_party/esp-nn
ESP_PREFIX ?= build/s31-tools/riscv32-esp-elf/bin/riscv32-esp-elf-
ifeq ($(wildcard $(MICRO)/micro_interpreter.cc),)
$(error Run ai-tools/setup.sh to fetch the pinned ESP-TFLite-Micro sources)
endif
ifneq ($(filter test test-panel test-both $(OUT)/esp32sim.%,$(MAKECMDGOALS)),)
$(error AI_DEMO=1 requires XespV. Use test-ai with esp-emu)
endif
S31_LINKER := $(abspath $(ESP_PREFIX)ld)
ARCH := -march=rv32imac_zicsr -mabi=ilp32
AI_FLAGS := -MMD -MP -Os -ffunction-sections -fdata-sections -msmall-data-limit=0 -fno-unwind-tables \
            -Iai-tools/compat -include sdkconfig.h -I$(NN)/include -I$(NN)/src/common
CXX_FLAGS := $(ARCH) $(AI_FLAGS) -std=gnu++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics \
             -DNDEBUG -DTF_LITE_STATIC_MEMORY -DTF_LITE_STRIP_ERROR_STRINGS -DESP_NN \
             -DFLATBUFFERS_LOCALE_INDEPENDENT=0 -DFLATBUFFERS_PREFER_PRINTF=1 \
             -I$(TFLM) -I$(TFLM)/third_party/flatbuffers/include
MICRO_SRC := flatbuffer_conversions flatbuffer_utils memory_helpers micro_allocation_info micro_allocator \
             micro_common micro_context micro_interpreter micro_interpreter_context micro_interpreter_graph \
             micro_op_resolver micro_resource_variable micro_utils \
             arena_allocator/single_arena_buffer_allocator arena_allocator/persistent_arena_buffer_allocator \
             arena_allocator/non_persistent_arena_buffer_allocator memory_planner/greedy_memory_planner \
             memory_planner/linear_memory_planner kernels/kernel_util kernels/fully_connected_common \
             kernels/internal/common kernels/internal/quantization_util kernels/internal/portable_tensor_utils \
             kernels/internal/tensor_ctypes kernels/esp_nn/fully_connected
# micro_speech: the yes/no model and its audio preprocessor.
MICRO_SRC += $(addprefix kernels/,depthwise_conv depthwise_conv_common conv_common softmax softmax_common reshape \
             reshape_common cast strided_slice strided_slice_common concatenation mul mul_common add add_common \
             div maximum_minimum)
SIGNAL_SRC := $(addprefix micro/kernels/,window fft_auto_scale_common fft_auto_scale_kernel rfft energy filter_bank \
              filter_bank_square_root filter_bank_square_root_common filter_bank_spectral_subtraction pcan \
              filter_bank_log) \
              $(addprefix src/,window fft_auto_scale rfft_int16 rfft_int32 rfft_float energy filter_bank \
              filter_bank_square_root filter_bank_spectral_subtraction pcan_argc_fixed filter_bank_log log max_abs \
              msb_32 msb_64 square_root_32 square_root_64 kiss_fft_wrappers/kiss_fft_int16 \
              kiss_fft_wrappers/kiss_fft_int32 kiss_fft_wrappers/kiss_fft_float)
SPEECH := $(TFLM)/examples/micro_speech
AI_OBJS := $(addprefix $(AI)/,$(addsuffix .o,$(MICRO_SRC))) $(AI)/esp_nn.o \
           $(addprefix $(AI)/signal/,$(addsuffix .o,$(SIGNAL_SRC))) $(AI)/speech_model.o $(AI)/speech.o $(AI)/libc.o
$(AI)/%.o: $(MICRO)/%.cc ai-tools/runtime.mk ai-tools/compat/sdkconfig.h ai-tools/compat/esp_timer.h
	@mkdir -p $(@D)
	@$(ESP_PREFIX)g++ $(CXX_FLAGS) -c $< -o $@
$(AI)/signal/%.o: $(TFLM)/signal/%.cc ai-tools/runtime.mk
	@mkdir -p $(@D)
	@$(ESP_PREFIX)g++ $(CXX_FLAGS) -I$(TFLM)/third_party/kissfft -c $< -o $@
$(AI)/speech_model.o: $(SPEECH)/main/model.cc ai-tools/runtime.mk
	$(ESP_PREFIX)g++ $(CXX_FLAGS) -c $< -o $@
$(AI)/speech.o: ai-tools/speech.cc ai-tools/runtime.mk
	$(ESP_PREFIX)g++ $(CXX_FLAGS) -I$(SPEECH)/main -c $< -o $@
$(AI)/libc.o: ai-tools/compat/libc.c ai-tools/runtime.mk
	$(ESP_PREFIX)gcc $(ARCH) $(AI_FLAGS) -fno-builtin -fno-tree-loop-distribute-patterns -c $< -o $@
$(AI)/esp_nn.o: $(NN)/src/fully_connected/esp_nn_fully_connected_s8_riscv_pie.c ai-tools/runtime.mk ai-tools/compat/sdkconfig.h
	$(ESP_PREFIX)gcc -march=rv32imac_zicsr_xespv2p2_xesploop -mabi=ilp32 $(AI_FLAGS) -c $< -o $@
-include $(AI_OBJS:.o=.d) $(AI)/inference.d

$(AI)/inference.o: ai-tools/inference.cc ai-tools/runtime.mk
	$(ESP_PREFIX)g++ $(CXX_FLAGS) -c $< -o $@

AI_LIBS := $(shell $(ESP_PREFIX)gcc $(ARCH) -print-file-name=libm.a) $(shell $(ESP_PREFIX)gcc $(ARCH) -print-libgcc-file-name)
SRC += ai-tools/fixtures.S $(AI_OBJS) $(AI)/inference.o $(AI_LIBS)
FLAGS += -DNSK_TFLM -Wl,--wrap=esp_nn_fully_connected_s8_riscv_pie
$(OUT)/nsk.elf: ai-tools/digits.tflite ai-tools/digits.cases

.PHONY: digits-test
digits-test: $(OUT)/flash.bin
	$(ESP_EMU) $(EMU_ARGS) --timeout 5s --inject-on 'nsk> ' \
	    --inject 'digits\naccel\ndigits\nuptime\n' --exit-on ' ms' \
	    >$(OUT)/digits.log 2>&1 || { cat $(OUT)/digits.log; exit 1; }
	@cat $(OUT)/digits.log
	@test "$$(grep -c '^TFLM ESP-NN digits 31/32 correct, 320 scores match LiteRT, 64 PIE calls' $(OUT)/digits.log)" -eq 2
	@test "$$(grep -c '^CPU1 XespV INT8 dense and INT16 DSP OK' $(OUT)/digits.log)" -eq 2
	@grep -q '^NSK ESP32-S31 PASS' $(OUT)/digits.log
	@! grep -Eq 'FAIL|^trap |stack overflow|mismatch|^error ' $(OUT)/digits.log

# Recordings that come with micro_speech, through the I2S model and the driver.
WORDS := $(addprefix $(SPEECH)/test_data/,$(addsuffix _1000ms.wav,yes noise no))
$(OUT)/words.wav: tools/s31media.py ai-tools/runtime.mk
	mkdir -p $(OUT)
	python3 $< words $@ 1200 $(WORDS)

.PHONY: speech-test
speech-test: $(OUT)/flash.bin $(OUT)/words.wav
	$(ESP_EMU) $(EMU_ARGS) --timeout 15s --inject-on 'nsk> ' \
	    --inject 'speech 8\ndigits\naccel\nuptime\n' --exit-on 'uptime ' $(MIC_ARGS) $(OUT)/words.wav \
	    >$(OUT)/speech.log 2>&1 || { cat $(OUT)/speech.log; exit 1; }
	@grep -E '^(heard|speech [0-9])' $(OUT)/speech.log
	@test "$$(grep -Eo '^heard [a-z]+' $(OUT)/speech.log | tr '\n' ' ')" = 'heard yes heard no '
	@grep -Eq '^speech 8000 ms audio, 79 inferences, .* overruns 0' $(OUT)/speech.log
	@grep -q '^TFLM ESP-NN digits 31/32 correct' $(OUT)/speech.log
	@test "$$(grep -c '^CPU1 XespV INT8 dense and INT16 DSP OK' $(OUT)/speech.log)" -eq 2
	@! grep -Eq 'FAIL|^trap |stack overflow|^error |fatal' $(OUT)/speech.log
