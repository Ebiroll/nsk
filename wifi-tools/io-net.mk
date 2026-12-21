# WIFI=1: io-net, the network process, with Espressif's Wi-Fi driver for the
# ESP32-S31. A separate ELF file at NET_FLASH in flash; the kernel loads it
# into PSRAM when the wifi command is first used.
WIFI_OUT := build/wifi
ESP_IDF ?= $(WIFI_OUT)/esp-idf
ESP_PREFIX ?= build/s31-tools/riscv32-esp-elf/bin/riscv32-esp-elf-
IDF := $(ESP_IDF)/components
ifeq ($(wildcard $(IDF)/esp_wifi/lib/esp32s31/libnet80211.a),)
$(error Run wifi-tools/setup.sh to fetch the pinned ESP-IDF sources and Wi-Fi libraries)
endif

# Unchanged sources of ESP-IDF
CRYPTO := mbedtls/mbedtls/tf-psa-crypto
WPA := wpa_supplicant
IDF_SRC := esp_wifi/esp32s31/esp_adapter.c esp_wifi/src/wifi_init.c esp_wifi/src/lib_printf.c \
           esp_wifi/regulatory/esp_wifi_regulatory.c esp_coex/esp32s31/esp_coex_adapter.c \
           $(addprefix esp_phy/src/,lib_printf.c phy_common.c phy_init.c phy_override.c) \
           esp_phy/esp32s31/phy_init_data.c esp_timer/src/ets_timer_legacy.c \
           $(addprefix esp_hw_support/,modem/modem_clock.c modem/port/esp32s31/modem_clock_impl.c periph_ctrl.c \
             regi2c_ctrl.c hw_random.c adc_share_hw_ctrl.c port/esp32s31/sar_periph_ctrl.c port/esp32s31/pmu_init.c \
             port/esp32s31/pmu_param.c \
             sar_tsens_ctrl.c sar_periph_ctrl_common.c) \
           esp_hal_regi2c/esp32s31/regi2c_impl.c esp_hal_ana_conv/temperature_sensor_hal.c esp_hal_ana_conv/esp32s31/temperature_sensor_periph.c \
           hal/esp32s31/modem_clock_hal.c
# WPA supplicant
IDF_SRC += $(addprefix $(WPA)/,port/os_xtensa.c port/eloop.c \
             $(addprefix src/ap/,ap_config.c wpa_auth.c wpa_auth_ie.c pmksa_cache_auth.c) \
             $(addprefix src/common/,sae.c sae_pk.c dragonfly.c wpa_common.c ieee802_11_common.c) \
             $(addprefix src/crypto/,aes-siv.c sha256-kdf.c ccmp.c aes-gcm.c crypto_ops.c dh_group5.c dh_groups.c \
               sha256-prf.c sha1-prf.c rc4.c aes-wrap.c aes-unwrap.c aes-ccm.c) \
             $(addprefix src/rsn_supp/,pmksa_cache.c wpa.c wpa_ie.c) \
             $(addprefix src/utils/,base64.c common.c wpabuf.c wpa_debug.c) \
             $(addprefix src/wps/,wps.c wps_attr_build.c wps_attr_parse.c wps_attr_process.c wps_common.c \
               wps_dev_attr.c wps_enrollee.c) src/eap_common/eap_wsc_common.c src/eap_peer/eap_common.c \
             $(addprefix esp_supplicant/src/,esp_wpa_main.c esp_wpas_glue.c esp_common.c esp_wps.c esp_wpa3.c esp_owe.c \
               crypto/crypto_mbedtls.c crypto/crypto_mbedtls-bignum.c crypto/crypto_mbedtls-ec.c))
# Cryptography in software, for the supplicant
IDF_SRC += mbedtls/port/esp_hardware.c mbedtls/port/esp_mem.c \
           $(addprefix $(CRYPTO)/drivers/builtin/src/,aes.c bignum.c bignum_core.c ccm.c cipher.c cipher_wrap.c cmac.c \
             ecdsa.c ecp.c ecp_curves.c gcm.c hmac_drbg.c md5.c psa_crypto_aead.c psa_crypto_cipher.c psa_crypto_ecp.c \
             psa_crypto_ffdh.c psa_crypto_hash.c psa_crypto_mac.c psa_crypto_rsa.c psa_crypto_xof.c psa_util_internal.c \
             rsa.c rsa_alt_helpers.c sha1.c sha256.c sha3.c sha512.c) \
           $(addprefix $(CRYPTO)/extras/,md.c pk.c pk_ecc.c pk_rsa.c pk_wrap.c pkparse.c pkwrite.c) \
           $(addprefix $(CRYPTO)/platform/,platform.c platform_util.c threading.c) \
           $(addprefix $(CRYPTO)/utilities/,asn1parse.c asn1write.c base64.c constant_time.c oid.c pem.c pkcs5.c) \
           $(addprefix $(CRYPTO)/core/,psa_crypto.c psa_crypto_client.c psa_crypto_slot_management.c \
             psa_crypto_storage.c psa_util.c psa_crypto_driver_wrappers_no_static.c)
IDF_OBJS := $(IDF_SRC:%.c=$(WIFI_OUT)/idf/%.o)

IDF_INC := esp_wifi/include esp_wifi/include/local esp_wifi/wifi_apps/include esp_wifi/wifi_apps/nan_app/include \
           esp_wifi/wifi_apps/roaming_app/include esp_wifi/remote/include esp_phy/include esp_phy/esp32s31/include \
           esp_coex/include esp_event/include esp_netif/include esp_timer/include esp_timer/private_include esp_driver_gpio/include esp_pm/include nvs_flash/include \
           esp_partition/include esp_blockdev/include efuse/include efuse/esp32s31/include esp_psram/include \
           $(WPA)/include $(WPA)/port/include $(WPA)/esp_supplicant/include $(WPA)/src $(WPA)/src/utils \
           $(WPA)/esp_supplicant/src \
           esp_libc/platform_include freertos/config/include freertos/config/include/freertos \
           freertos/config/riscv/include freertos/FreeRTOS-Kernel/include \
           freertos/FreeRTOS-Kernel/portable/riscv/include freertos/FreeRTOS-Kernel/portable/riscv/include/freertos \
           freertos/esp_additions/include $(addprefix esp_hw_support/,include include/soc ldo/include \
           debug_probe/include etm/include power_supply/include modem/include port/esp32s31/include port/esp32s31 \
           port/esp32s31/private_include port/include) heap/include log/include \
           soc/include soc/esp32s31 soc/esp32s31/include soc/esp32s31/register \
           hal/platform_port/include hal/esp32s31/include hal/include \
           esp_rom/include esp_rom/esp32s31/include esp_rom/esp32s31/include/esp32s31 esp_rom/esp32s31 \
           esp_common/include esp_system/include esp_system/port/soc esp_system/port/include/riscv \
           esp_system/port/include/private esp_stdio/include riscv/include vfs/include \
           esp_sleep/include esp_sleep/port/esp32s31/include esp_mm/include esp_mspi/include esp_security/include \
           $(foreach h,gpio rtc_timer usb pmu regi2c uart debug_assist cache ana_conv dma mspi gpspi clock security,\
             esp_hal_$(h)/include esp_hal_$(h)/esp32s31/include)
IDF_ARCH := -march=rv32imafc_zicsr_zifencei -mabi=ilp32f
IDF_FLAGS := $(IDF_ARCH) -specs=picolibc.specs -std=gnu23 -Os -g -MMD -MP -w -ffunction-sections -fdata-sections \
             -fno-jump-tables -fno-tree-switch-conversion -fstrict-volatile-bitfields -msmall-data-limit=0 \
             -DESP_PLATFORM -D_GNU_SOURCE -DIDF_VER=\"v6.3\" -D__STDC_WANT_LIB_EXT1__=0 \
             -DSOC_MMU_PAGE_SIZE=CONFIG_MMU_PAGE_SIZE -DSOC_XTAL_FREQ_MHZ=CONFIG_XTAL_FREQ \
             -Iwifi-tools $(IDF_INC:%=-I$(IDF)/%)
$(WIFI_OUT)/nsk/wl_esp.o $(WIFI_OUT)/nsk/freertos.o $(WIFI_OUT)/idf/mbedtls/%.o $(WIFI_OUT)/idf/$(WPA)/%.o: IDF_FLAGS += \
    -DMBEDTLS_CONFIG_FILE=\"crypto_config.h\" -DTF_PSA_CRYPTO_USER_CONFIG_FILE=\"crypto_config.h\" \
    -DMBEDTLS_MAJOR_VERSION=4 $(addprefix -I$(IDF)/mbedtls/,port/include port/psa_driver/include \
      port/psa_crypto_storage/include mbedtls/include mbedtls/library $(addprefix mbedtls/tf-psa-crypto/,include core \
      dispatch extras platform utilities drivers/builtin/src drivers/builtin/include drivers/everest/include \
      drivers/p256-m/p256-m))
$(WIFI_OUT)/idf/$(WPA)/%.o: IDF_FLAGS += -I$(IDF)/$(WPA)/src/common -I$(IDF)/$(WPA)/src/crypto \
    -I$(IDF)/$(WPA)/esp_supplicant/include/esp_private -D__ets__ -DESP_SUPPLICANT -DESPRESSIF_USE -DUSE_WPA2_TASK \
    -DCONFIG_CRYPTO_MBEDTLS -DCONFIG_ECC -DCONFIG_GMAC -DCONFIG_IEEE80211W -DCONFIG_NO_RADIUS -DCONFIG_OWE_STA \
    -DCONFIG_SAE_H2E -DCONFIG_SAE_PK -DCONFIG_SHA256 -DCONFIG_WPA3_COMPAT -DCONFIG_WPA3_SAE -DCONFIG_WPS \
    -DIEEE8021X_EAPOL -DEAP_PEER_METHOD
$(WIFI_OUT)/idf/$(CRYPTO)/platform/threading.o: IDF_FLAGS += \
    $(foreach f,init destroy lock unlock,-Dpthread_mutex_$(f)=nsk_mbedtls_mutex_$(f))
# the driver's interrupts go to os.c
$(WIFI_OUT)/idf/esp_wifi/esp32s31/esp_adapter.o: IDF_FLAGS += \
    -Desp_rom_route_intr_matrix=nsk_route_interrupt -Dintr_handler_set=nsk_interrupt_handler \
    -Desprv_int_enable=nsk_interrupt_enable -Desprv_int_disable=nsk_interrupt_disable \
    -Desprv_int_set_priority=nsk_interrupt_priority -Desprv_int_set_type=nsk_interrupt_type

$(WIFI_OUT)/idf/%.o: $(IDF)/%.c wifi-tools/sdkconfig.h wifi-tools/io-net.mk
	@mkdir -p $(@D)
	@$(ESP_PREFIX)gcc $(IDF_FLAGS) -c $< -o $@
ESP_OBJS := $(WIFI_OUT)/nsk/freertos.o $(WIFI_OUT)/nsk/wl_esp.o
$(ESP_OBJS): $(WIFI_OUT)/nsk/%.o: user/wifi/esp/%.c wifi-tools/sdkconfig.h wifi-tools/io-net.mk
	@mkdir -p $(@D)
	$(ESP_PREFIX)gcc $(IDF_FLAGS) -Wall -Wno-unused-parameter -c $< -o $@

# NSK's part: the C library, io-net, lwIP. Built like programs, but for
# the floating-point convention of Espressif's libraries.
NET_FLAGS := $(filter-out -march=% -mabi=%,$(USER_FLAGS)) -march=rv32imafc_zicsr -mabi=ilp32f -Os -MMD -MP \
             -DWL_ESP -DSO_REUSE=1 -Iuser/net -Iuser/wifi -Ithird_party/lwip/src/include
NET_SRC := $(patsubst %,user/lib/%.c,atexit crt0 malloc posix pthread scanf stdio stdlib string strtod time unistd) \
           $(addprefix user/net/,main.c sock.c wifi.c) user/wifi/esp/os.c \
           $(addprefix third_party/lwip/src/,$(addprefix core/,init.c def.c dns.c inet_chksum.c ip.c mem.c memp.c \
             netif.c pbuf.c tcp.c tcp_in.c tcp_out.c timeouts.c udp.c) \
             $(addprefix core/ipv4/,dhcp.c etharp.c icmp.c ip4.c ip4_addr.c ip4_frag.c) netif/ethernet.c)
NET_OBJS := $(NET_SRC:%.c=$(WIFI_OUT)/nsk/%.o)
$(WIFI_OUT)/nsk/%.o: %.c wifi-tools/io-net.mk
	@mkdir -p $(@D)
	@clang $(NET_FLAGS) -c $< -o $@
-include $(IDF_OBJS:.o=.d) $(ESP_OBJS:.o=.d) $(NET_OBJS:.o=.d)

ESP_LIBC := build/s31-tools/riscv32-esp-elf/picolibc/riscv32-esp-elf/lib/$(shell \
    $(ESP_PREFIX)gcc $(IDF_ARCH) -specs=picolibc.specs -print-multi-directory)
ROM_LD := $(addprefix $(IDF)/esp_rom/esp32s31/ld/esp32s31.rom.,ld api.ld coexist.ld net80211.ld phy.ld pp.ld) \
          $(IDF)/soc/esp32s31/ld/esp32s31.peripherals.ld
$(WIFI_OUT)/io-net.elf: $(NET_OBJS) $(ESP_OBJS) $(IDF_OBJS) wifi-tools/io-net.ld
	$(ESP_PREFIX)gcc $(IDF_ARCH) -nostdlib -static -Wl,--gc-sections,--no-relax,-z,max-page-size=16,--no-warn-rwx-segments \
	    -Wl,--wrap=free,--wrap=realloc,-Map=$@.map -T wifi-tools/io-net.ld $(ROM_LD:%=-T %) \
	    $(NET_OBJS) $(ESP_OBJS) $(IDF_OBJS) \
	    -L$(IDF)/esp_wifi/lib/esp32s31 -L$(IDF)/esp_phy/lib/esp32s31 -L$(IDF)/esp_coex/lib/esp32s31 \
	    -Wl,--start-group -lnet80211 -lpp -lcore -lphy -lbtbb -lcoexist -lmesh -lespnow -Wl,--end-group \
	    $(ESP_LIBC)/libc.a $(ESP_LIBC)/libm.a -lgcc -o $@
	$(ESP_PREFIX)size $@
$(WIFI_OUT)/io-net: $(WIFI_OUT)/io-net.elf
	@llvm-strip -o $@ $<
