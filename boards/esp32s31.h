#pragma once
#define BOARD_NAME "ESP32-S31"
#define NSK_RV32 1
#define TIMER_IRQ 17
#define IPI_IRQ 16
#define PSRAM_BASE 0x50000000u
#ifndef __ASSEMBLER__
unsigned kheap_internal_free(void);
void kheap_add_psram(unsigned bytes);
unsigned rv_psram_init(void);
void rv_psram_access(void);
int rv_start_secondary(void);
void rv_ack_ipi(void);
void rv_end_flashboot(void);
void rv_uart_rx_enable(void);
int rv_uart_read(void);
void rv_test_alarm(int enable);
int rv_attach(int irq, int edge);
int rv_mask_irq(unsigned id);
#endif
#ifndef __ASSEMBLER__
int wifi_join(const char *ssid);
int io_open(const char *path);
int io_read(int coid, void *data, unsigned len);
int accel_start(void);
int accel_test(void);
#ifdef NSK_TFLM
int accel_digits(void);
#endif
int services_start(void);
void shell_command(char *line);
int sd_command(const char *op, const char *path, const char *value);
int panel_draw(unsigned rgb, const char *text, unsigned len);
#endif
