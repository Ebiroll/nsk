#pragma once
#define BOARD_NAME "ESP32-S31"
#define NSK_RV32 1
#define TIMER_IRQ 17
#define IPI_IRQ 16
#define PSRAM_BASE 0x50000000u
/* The start of PSRAM holds the running program, linked for this address. */
#define PROGRAM_BASE PSRAM_BASE
#define PROGRAM_SIZE 0x100000u
/* After it, if flash holds one, the network process: io-net with the Wi-Fi
 * driver, linked for NET_BASE, with data in the SRAM below the kernel too. */
#define NET_BASE (PROGRAM_BASE + PROGRAM_SIZE)
#define NET_SIZE 0x200000u
#define NET_SRAM 0x2f000000u
#define NET_SRAM_SIZE 0x10000u
#define NET_FLASH 0x100000u
#ifndef __ASSEMBLER__
unsigned kheap_internal_free(void);
void kheap_add_psram(unsigned start, unsigned bytes);
unsigned rv_psram_init(void);
void rv_psram_access(void);
void *kmalloc_psram(unsigned n);
extern unsigned rv_psram_bytes;
void rv_sync_code(const void *p, unsigned n);
int rv_uart_poll(void);
int rv_start_secondary(void);
void rv_ack_ipi(void);
void rv_end_flashboot(void);
unsigned rv_cpu_320mhz(void);
void rv_uart_rx_enable(void);
int rv_uart_read(void);
void rv_test_alarm(int enable);
int rv_attach(int irq, int edge);
int rv_mask_irq(unsigned id);
#endif
#ifndef __ASSEMBLER__
int wifi_join(const char *ssid);                        /* esp32sim's simulated network */
int wifi_command(const char *op, char *args);
void wifi_auto(void);                                   /* joins the network of /etc/wifi.conf, if there is one */
int net_present(void);
int io_open(const char *path);
int io_read(int coid, void *data, unsigned len);
int io_close(int coid);
int mic_start(void);
int mic_command(unsigned seconds);
extern unsigned mic_overruns;
int camera_start(void);
int camera_command(unsigned frames);
int accel_start(void);
int accel_test(void);
#ifdef NSK_TFLM
int accel_digits(void);
int speech_command(unsigned seconds);
#endif
int services_start(void);
struct process;
int rv_thread_create(struct process *p, void *(*fn)(void *), void *arg, const void *attr,
                     int prio, int policy, const char *name);
/* Programs. All return an errno value below zero on failure. */
int program_start(const char *cmdline, int stopped);    /* the pid */
int program_start_net(const void *image, unsigned size);
int program_running(void);                              /* the pid, or 0 */
int program_named(const char *which);                   /* the same, if that is its name or pid */
int program_wait(int pid);
void program_result(int *code, int *signal);
const char *program_last(void);
int program_symbol(const char *name, unsigned *address);    /* a function's, if the file has symbols */
int program_store(const char *name, void *image, unsigned size);    /* takes a kmalloc block */
void program_list(void);
int debug_start(void);
int debug_command(const char *cmdline);                 /* debug [-t serial|tcp[:port]] [program [arguments]] */
int debug_trace(const char *command);                   /* trace ...: see tracecmd.c */
void shell_command(char *line);
int sd_command(const char *op, const char *path, const char *value);
int panel_draw(unsigned rgb, const char *text, unsigned len);
int panel_line(unsigned x0, unsigned y0, unsigned x1, unsigned y1, unsigned rgb);
#endif
