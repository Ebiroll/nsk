# The WebRTC program (make WEBRTC=1): libpeer and what it needs, fetched by
# tools/fetch-webrtc.sh into build/webrtc, and our port in user/webrtc.
# Included by the Makefile.

W           := build/webrtc
WO          := $(O)/webrtc
WEBRTC_OK   := $(W)/.fetched

# The list of patches as a file: removing one also means fetching again
WEBRTC_PATCHES := $(sort $(wildcard user/webrtc/patches/*.patch))
$(shell mkdir -p $(W); echo "$(WEBRTC_PATCHES)" | cmp -s - $(W)/.patches || echo "$(WEBRTC_PATCHES)" > $(W)/.patches)

$(WEBRTC_OK): tools/fetch-webrtc.sh $(WEBRTC_PATCHES) $(W)/.patches
	@tools/fetch-webrtc.sh $(W)
	@touch $@

MBED_SRCS   := $(wildcard $(W)/mbedtls/library/*.c)
SRTP_SRCS   := $(W)/libsrtp/srtp/srtp.c \
               $(addprefix $(W)/libsrtp/crypto/cipher/,aes.c aes_icm.c cipher.c null_cipher.c cipher_test_cases.c) \
               $(addprefix $(W)/libsrtp/crypto/hash/,auth.c hmac.c sha1.c null_auth.c auth_test_cases.c) \
               $(addprefix $(W)/libsrtp/crypto/kernel/,alloc.c crypto_kernel.c err.c key.c) \
               $(W)/libsrtp/crypto/math/datatypes.c \
               $(addprefix $(W)/libsrtp/crypto/replay/,rdb.c rdbx.c)
JSON_SRCS   := $(W)/cJSON/cJSON.c
MQTT_SRCS   := $(addprefix $(W)/coreMQTT/source/,core_mqtt.c core_mqtt_state.c core_mqtt_serializer.c)
NACL_SRCS   := third_party/tweetnacl/tweetnacl.c
PEER_SRCS   := $(addprefix $(W)/libpeer/src/,address.c agent.c base64.c dtls_srtp.c ice.c mdns.c peer.c \
               peer_connection.c ports.c rtcp.c rtp.c sctp.c sdp.c socket.c \
               ssl_transport.c stun.c utils.c)
PORT_SRCS   := $(wildcard user/webrtc/*.c)

# The sources list is only known after the fetch: these are the names
# the objects will have.
WEBRTC_SRCS := $(MBED_SRCS) $(SRTP_SRCS) $(JSON_SRCS) $(MQTT_SRCS) $(NACL_SRCS) $(PEER_SRCS) $(PORT_SRCS)
WEBRTC_OBJS := $(patsubst %.c,$(WO)/%.o,$(WEBRTC_SRCS))

# Built with floating point: cJSON keeps numbers as double, and libpeer
# passes them to it. NSK gives a thread FP state when it first uses it.
WEBRTC_CFLAGS := $(filter-out -mgeneral-regs-only -Wextra,$(USER_CFLAGS)) -Wno-unused-parameter \
               -Iuser/webrtc/include -Iuser/webrtc/srtp \
               -I$(W)/mbedtls/include -I$(W)/libsrtp/include -I$(W)/libsrtp/crypto/include \
               -I$(W)/cJSON -I$(W)/coreMQTT/source/include -I$(W)/coreMQTT/source/interface \
               -Ithird_party/tweetnacl \
               -I$(W)/libpeer/src -I$(W)/minih264 \
               -DMBEDTLS_USER_CONFIG_FILE='"nsk_mbedtls_config.h"' -DHAVE_CONFIG_H \
               -DCONFIG_USE_USRSCTP=0 -DCONFIG_DTLS_USE_ECDSA=1 -DCONFIG_IPV6=0 \
               -DCONFIG_STUN_KEEPALIVE_INTERVAL=5000 -DCONFIG_STUN_KEEPALIVE_TIMEOUT=15000 \
               -DMQTT_DO_NOT_USE_CUSTOM_CONFIG -DMQTT_PINGRESP_TIMEOUT_MS=15000U \
               -DCONFIG_TLS_READ_TIMEOUT=10000 \
               -D__BYTE_ORDER=__LITTLE_ENDIAN

$(WO)/%.o: %.c $(WEBRTC_OK) $(USER_DEPS) $(wildcard user/webrtc/include/*.h)
	@mkdir -p $(dir $@)
	@echo "  CC $<"
	@$(CC) $(WEBRTC_CFLAGS) -w -c $< -o $@

# cJSON formats and reads numbers with FP conversions the C library lacks
$(WO)/$(W)/cJSON/cJSON.o: WEBRTC_CFLAGS += -Dsprintf=cjson_sprintf -Dsscanf=cjson_sscanf \
                                          -include user/webrtc/include/cjson_fp.h

# The encoder (one header with its implementation in it) is not ours: no warnings
$(WO)/user/webrtc/minih264.o: user/webrtc/minih264.c $(WEBRTC_OK)
	@mkdir -p $(dir $@)
	@echo "  CC $<"
	@$(CC) $(WEBRTC_CFLAGS) -w -c $< -o $@

# Our own code: with warnings
$(WO)/user/webrtc/%.o: user/webrtc/%.c $(WEBRTC_OK) $(USER_DEPS) $(wildcard user/webrtc/include/*.h)
	@mkdir -p $(dir $@)
	@echo "  CC $<"
	@$(CC) $(WEBRTC_CFLAGS) -c $< -o $@

# A second make links it: only that one sees the fetched sources' names
$(O)/user/webrtc: $(WEBRTC_OK) $(USER_LIB) user/user.ld FORCE
	@$(MAKE) --no-print-directory $(WO)/webrtc.elf
	@mkdir -p $(O)/user
	@cmp -s $(WO)/webrtc.elf $@ || cp $(WO)/webrtc.elf $@

$(WO)/webrtc.elf: $(WEBRTC_OBJS) $(USER_LIB) user/user.ld
	@echo "  USER webrtc (with libpeer, mbedTLS, libsrtp)"
	@$(LD) -nostdlib -z max-page-size=4096 -T user/user.ld -o $@ $(WEBRTC_OBJS) $(USER_LIB)

FORCE:

USER_BINS   += $(O)/user/webrtc

# The viewer page with termlib.js beside it: open build/webrtc/viewer/index.html
WEBRTC_VIEWER := $(W)/viewer/index.html
$(WEBRTC_VIEWER): user/webrtc/viewer.html $(WEBRTC_OK)
	@rm -rf $(W)/viewer && mkdir -p $(W)/viewer
	@cp -r $(W)/termlib $(W)/viewer/termlib
	@cp user/webrtc/viewer.html $@
	@echo "  PAGE $@"
$(O)/user/webrtc: $(WEBRTC_VIEWER)
