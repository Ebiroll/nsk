/*
 * mbedTLS 3.6 on NSK: the default configuration (mbedtls_config.h), with
 * this file applied after it (MBEDTLS_USER_CONFIG_FILE).
 *
 * What WebRTC needs: DTLS 1.2 with the SRTP extension and cookies, a
 * self-signed ECDSA certificate made at start-up, and TLS 1.2 for the MQTT
 * connection to the signaling broker.
 *
 * NSK has no files for mbedTLS, no BSD-socket helpers it needs (libpeer
 * brings its own) and no clock of the date: time() counts from boot, so
 * certificate dates are not checked (MBEDTLS_HAVE_TIME_DATE off).
 */
#undef MBEDTLS_FS_IO
#undef MBEDTLS_NET_C
#undef MBEDTLS_HAVE_TIME_DATE
#undef MBEDTLS_PSA_ITS_FILE_C
#undef MBEDTLS_PSA_CRYPTO_STORAGE_C
#undef MBEDTLS_SELF_TEST
#undef MBEDTLS_AESCE_C              /* run-time detection needs Linux */
#undef MBEDTLS_SSL_PROTO_TLS1_3     /* TLS 1.2 is enough, and smaller */

/* Entropy: /dev/random (the board's RNG), see mbedtls_hardware_poll() */
#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_ENTROPY_HARDWARE_ALT

/* Timers for DTLS retransmission, from ClockTime(): include/timing_alt.h */
#define MBEDTLS_TIMING_ALT

#define MBEDTLS_SSL_DTLS_SRTP

/* Fewer, larger records are fine; keep memory per connection down */
#define MBEDTLS_SSL_IN_CONTENT_LEN      8192
#define MBEDTLS_SSL_OUT_CONTENT_LEN     4096

/* Milliseconds for the SSL cache and cookies, from ClockTime(): port.c */
#define MBEDTLS_PLATFORM_MS_TIME_ALT

/* No 128-bit division in the C library (no libgcc / compiler-rt) */
#define MBEDTLS_NO_UDBL_DIVISION
