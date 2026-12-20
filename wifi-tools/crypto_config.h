/* ESP-IDF's settings for Mbed TLS, without keys held by the HMAC unit */
#pragma once
#include "mbedtls/esp_config.h"
#undef ESP_HMAC_OPAQUE_DRIVER_ENABLED
