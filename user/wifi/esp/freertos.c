/*
 * Espressif's Wi-Fi driver on NSK: the parts of FreeRTOS and ESP-IDF that
 * the driver, its adapter (esp_adapter.c) and the WPA supplicant call.
 * They are built unchanged, with their own headers, and find these
 * functions when io-net is linked. Interrupt handlers run as threads, so
 * the ...FromISR calls are the plain ones.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/lock.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "esp_sleep.h"
#include "hal/clk_gate_ll.h"
#include "hal/clk_tree_ll.h"
#include "hal/efuse_ll.h"
#include "hal/modem_clock_ll.h"
#include "hal/modem_lpcon_ll.h"
#include "hal/regi2c_ctrl_ll.h"
#include "esp_private/esp_modem_clock.h"
#include "esp_private/esp_pmu.h"
#include "esp_private/regi2c_ctrl.h"
#include "soc/regi2c_lp_bias.h"
#include "soc/periph_defs.h"
#include "soc/rtc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "psa/crypto.h"
#include "psa/internal_trusted_storage.h"
#include "os.h"

static uint64_t deadline(TickType_t ticks)
{
    return ticks == portMAX_DELAY ? OS_FOREVER : os_now() + ticks * (1000000000ULL / configTICK_RATE_HZ);
}

/* ---- critical sections ---- */

void vPortEnterCritical(void)                       { os_lock(); }
void vPortExitCritical(void)                        { os_unlock(); }
UBaseType_t xPortSetInterruptMaskFromISR(void)      { os_lock(); return 0; }
void vPortClearInterruptMaskFromISR(UBaseType_t level) { (void)level; os_unlock(); }
BaseType_t xPortInIsrContext(void)                  { return pdFALSE; }
void vPortYield(void)                               { }     /* the kernel has switched already */
void vPortYieldFromISR(void)                        { }

/* ---- queues, semaphores and mutexes ---- */

struct queue {
    struct os_sync changed, mutex;
    int            is_mutex;
    unsigned       length, size, count, first;
    uint8_t       *data;
    StaticQueue_t *caller;                          /* what the static calls were given; not used */
};

static QueueHandle_t queue_new(unsigned length, unsigned size, unsigned count, StaticQueue_t *caller)
{
    struct queue *q = calloc(1, sizeof(*q) + (size_t)length * size);
    if (q) {
        q->length = length;
        q->size = size;
        q->count = count;
        q->data = (uint8_t *)(q + 1);
        q->caller = caller;
    }
    return (QueueHandle_t)q;
}

QueueHandle_t xQueueGenericCreate(const UBaseType_t length, const UBaseType_t size, const uint8_t type)
{
    return queue_new(length, size, 0, 0);
}

QueueHandle_t xQueueGenericCreateStatic(const UBaseType_t length, const UBaseType_t size, uint8_t *storage,
                                        StaticQueue_t *queue, const uint8_t type)
{
    return queue_new(length, size, 0, queue);
}

QueueHandle_t xQueueCreateCountingSemaphore(const UBaseType_t max, const UBaseType_t initial)
{
    return queue_new(max, 0, initial, 0);
}

QueueHandle_t xQueueCreateMutex(const uint8_t type)
{
    struct queue *q = (struct queue *)queue_new(1, 0, 1, 0);
    if (q) {
        q->is_mutex = 1;
        os_mutex_init(&q->mutex);
    }
    return (QueueHandle_t)q;
}

void vQueueDelete(QueueHandle_t queue) { free(queue); }

BaseType_t xQueueGenericGetStaticBuffers(QueueHandle_t queue, uint8_t **storage, StaticQueue_t **caller)
{
    *caller = ((struct queue *)queue)->caller;
    return *caller != 0;
}

BaseType_t xQueueGenericSend(QueueHandle_t queue, const void *item, TickType_t ticks, const BaseType_t where)
{
    struct queue *q = (struct queue *)queue;
    if (q->is_mutex)
        return os_mutex_unlock(&q->mutex);
    uint64_t until = 0;
    os_lock();
    while (q->count == q->length && where != queueOVERWRITE) {
        if (!until)
            until = deadline(ticks);
        if (!ticks || !os_wait(&q->changed, until)) {
            os_unlock();
            return errQUEUE_FULL;
        }
    }
    unsigned at = (q->first + q->count) % q->length;
    if (where == queueSEND_TO_FRONT)
        at = q->first = (q->first + q->length - 1) % q->length;
    else if (q->count == q->length)
        at = q->first;
    if (q->size)
        memcpy(q->data + at * q->size, item, q->size);
    if (q->count < q->length)
        q->count++;
    os_wake(&q->changed);
    os_unlock();
    return pdTRUE;
}

static BaseType_t take(struct queue *q, void *item, TickType_t ticks, int keep)
{
    if (q->is_mutex)
        return os_mutex_lock(&q->mutex, deadline(ticks));
    uint64_t until = 0;
    os_lock();
    while (!q->count) {
        if (!until)
            until = deadline(ticks);
        if (!ticks || !os_wait(&q->changed, until)) {
            os_unlock();
            return errQUEUE_EMPTY;
        }
    }
    if (q->size)
        memcpy(item, q->data + q->first * q->size, q->size);
    if (!keep) {
        q->first = (q->first + 1) % q->length;
        q->count--;
        os_wake(&q->changed);
    }
    os_unlock();
    return pdTRUE;
}

BaseType_t xQueueReceive(QueueHandle_t q, void *const item, TickType_t ticks) { return take((struct queue *)q, item, ticks, 0); }
BaseType_t xQueuePeek(QueueHandle_t q, void *const item, TickType_t ticks)    { return take((struct queue *)q, item, ticks, 1); }
BaseType_t xQueueSemaphoreTake(QueueHandle_t q, TickType_t ticks)             { return take((struct queue *)q, 0, ticks, 0); }
BaseType_t xQueueTakeMutexRecursive(QueueHandle_t q, TickType_t ticks)        { return take((struct queue *)q, 0, ticks, 0); }
BaseType_t xQueueGiveMutexRecursive(QueueHandle_t q)                          { return xQueueGenericSend(q, 0, 0, queueSEND_TO_BACK); }

BaseType_t xQueueGenericSendFromISR(QueueHandle_t q, const void *const item, BaseType_t *const woken, const BaseType_t where)
{
    return xQueueGenericSend(q, item, 0, where);
}

BaseType_t xQueueGiveFromISR(QueueHandle_t q, BaseType_t *const woken) { return xQueueGenericSend(q, 0, 0, queueSEND_TO_BACK); }
BaseType_t xQueueReceiveFromISR(QueueHandle_t q, void *const item, BaseType_t *const woken) { return xQueueReceive(q, item, 0); }

UBaseType_t uxQueueMessagesWaiting(const QueueHandle_t queue)
{
    os_lock();
    UBaseType_t n = ((struct queue *)queue)->count;
    os_unlock();
    return n;
}

/* The _lock_t of the C library, made on first use. */
void _lock_init_recursive(_lock_t *lock)
{
    os_lock();
    if (!*lock)
        *(QueueHandle_t *)lock = xSemaphoreCreateRecursiveMutex();
    os_unlock();
}

void _lock_init(_lock_t *lock)      { _lock_init_recursive(lock); }
void _lock_acquire(_lock_t *lock)
{
    if (!*lock)
        _lock_init_recursive(lock);
    xQueueSemaphoreTake(*(QueueHandle_t *)lock, portMAX_DELAY);
}
void _lock_acquire_recursive(_lock_t *lock) { _lock_acquire(lock); }
void _lock_release(_lock_t *lock)           { xSemaphoreGive(*(QueueHandle_t *)lock); }
void _lock_release_recursive(_lock_t *lock) { _lock_release(lock); }

/* Mbed TLS's threading layer, compiled to call these: the pthread types of
 * its C library are not NSK's. */
int nsk_mbedtls_mutex_init(QueueHandle_t *m, const void *attr)  { *m = xSemaphoreCreateMutex(); return *m ? 0 : -1; }
int nsk_mbedtls_mutex_destroy(QueueHandle_t *m)                 { vQueueDelete(*m); return 0; }
int nsk_mbedtls_mutex_lock(QueueHandle_t *m)
{
    os_lock();
    if (*(intptr_t *)m == -1)           /* PTHREAD_MUTEX_INITIALIZER there */
        nsk_mbedtls_mutex_init(m, 0);
    os_unlock();
    return !xSemaphoreTake(*m, portMAX_DELAY);
}
int nsk_mbedtls_mutex_unlock(QueueHandle_t *m)                  { return !xSemaphoreGive(*m); }

/* ---- event groups ---- */

struct group { struct os_sync changed; EventBits_t bits; };

EventGroupHandle_t xEventGroupCreate(void)      { return calloc(1, sizeof(struct group)); }
void vEventGroupDelete(EventGroupHandle_t g)    { free(g); }

EventBits_t xEventGroupSetBits(EventGroupHandle_t handle, const EventBits_t bits)
{
    struct group *g = (struct group *)handle;
    os_lock();
    EventBits_t now = g->bits |= bits;
    os_wake(&g->changed);
    os_unlock();
    return now;
}

EventBits_t xEventGroupClearBits(EventGroupHandle_t handle, const EventBits_t bits)
{
    struct group *g = (struct group *)handle;
    os_lock();
    EventBits_t before = g->bits;
    g->bits &= ~bits;
    os_unlock();
    return before;
}

EventBits_t xEventGroupWaitBits(EventGroupHandle_t handle, const EventBits_t bits, const BaseType_t clear,
                                const BaseType_t all, TickType_t ticks)
{
    struct group *g = (struct group *)handle;
    uint64_t until = deadline(ticks);
    int met;
    os_lock();
    while (!(met = all ? (g->bits & bits) == bits : (g->bits & bits) != 0))
        if (!ticks || !os_wait(&g->changed, until))
            break;
    EventBits_t now = g->bits;
    if (met && clear)
        g->bits &= ~bits;
    os_unlock();
    return now;
}

/* ---- tasks: the handle is the thread's number ---- */

struct task { TaskFunction_t fn; void *arg; };

static void task_main(void *arg)
{
    struct task t = *(struct task *)arg;
    free(arg);
    os_lock();                          /* until the creator has stored the handle */
    os_unlock();
    t.fn(t.arg);
}

BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *const name, const uint32_t stack, void *const arg,
                                   UBaseType_t priority, TaskHandle_t *const handle, const BaseType_t cpu)
{
    struct task *t = malloc(sizeof(*t));
    if (!t)
        return errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY;
    *t = (struct task){ fn, arg };
    os_lock();
    /* The numbers mean the same in NSK, but programs run at 10: stay above them. */
    int id = os_thread(task_main, t, name, stack + 4096, priority < 11 ? 11 : (int)priority);
    if (handle)
        *handle = id > 0 ? (TaskHandle_t)id : 0;
    os_unlock();
    if (id > 0)
        return pdPASS;
    free(t);
    return errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY;
}

void vTaskDelete(TaskHandle_t task)
{
    if (!task || (int)task == os_self())
        os_thread_end();
    ESP_LOGE("nsk", "a task cannot delete another one");
}

void vTaskDelay(const TickType_t ticks)     { os_delay(ticks * (1000000000ULL / configTICK_RATE_HZ)); }
TickType_t xTaskGetTickCount(void)          { return os_now() / (1000000000ULL / configTICK_RATE_HZ); }
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return (TaskHandle_t)os_self(); }

/* ---- esp_timer: callbacks run in one thread, in order ---- */

struct esp_timer {
    struct esp_timer *next;             /* while active */
    uint64_t due, period;
    int active;
    esp_timer_cb_t fn;
    void *arg;
};
static struct esp_timer *timers;
static struct os_sync timers_changed;

static void timer_thread(void *arg)
{
    os_lock();
    for (;;) {
        struct esp_timer **at = &timers;
        for (struct esp_timer **t = &timers; *t; t = &(*t)->next)
            if ((*t)->due < (*at)->due)
                at = t;
        struct esp_timer *t = *at;
        if (!t || t->due > os_now()) {
            os_wait(&timers_changed, t ? t->due : OS_FOREVER);
            continue;
        }
        if (t->period) {
            t->due += t->period;
        } else {
            *at = t->next;
            t->active = 0;
        }
        esp_timer_cb_t fn = t->fn;
        arg = t->arg;                   /* the callback may delete the timer */
        os_unlock();
        fn(arg);
        os_lock();
    }
}

esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *timer)
{
    static int started;
    struct esp_timer *t = calloc(1, sizeof(*t));
    if (!t)
        return ESP_ERR_NO_MEM;
    t->fn = args->callback;
    t->arg = args->arg;
    *timer = t;
    os_lock();
    if (!started++)
        os_thread(timer_thread, 0, "esp_timer", 8192, 22);
    os_unlock();
    return ESP_OK;
}

static esp_err_t timer_start(struct esp_timer *t, uint64_t us, uint64_t period)
{
    esp_err_t err = ESP_ERR_INVALID_STATE;
    os_lock();
    if (!t->active) {
        t->due = os_now() + us * 1000;
        t->period = period * 1000;
        t->active = 1;
        t->next = timers;
        timers = t;
        os_wake(&timers_changed);
        err = ESP_OK;
    }
    os_unlock();
    return err;
}

esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t us)       { return timer_start(t, us, 0); }
esp_err_t esp_timer_start_periodic(esp_timer_handle_t t, uint64_t us)   { return timer_start(t, us, us); }

esp_err_t esp_timer_stop(esp_timer_handle_t t)
{
    esp_err_t err = ESP_ERR_INVALID_STATE;
    os_lock();
    if (t->active) {
        struct esp_timer **at = &timers;
        while (*at != t)
            at = &(*at)->next;
        *at = t->next;
        t->active = 0;
        err = ESP_OK;
    }
    os_unlock();
    return err;
}

esp_err_t esp_timer_delete(esp_timer_handle_t t)
{
    if (!t)
        return ESP_ERR_INVALID_ARG;
    esp_timer_stop(t);
    free(t);
    return ESP_OK;
}

bool esp_timer_is_active(esp_timer_handle_t t)  { return t->active; }
int64_t esp_timer_get_time(void)                { return os_now() / 1000; }

/* ---- memory ---- */

void *heap_caps_malloc(size_t size, uint32_t caps)
{
    return caps & (MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) ? os_sram_alloc(size) : malloc(size);
}

void *heap_caps_calloc(size_t n, size_t size, uint32_t caps)
{
    void *p = size && n > SIZE_MAX / size ? 0 : heap_caps_malloc(n * size, caps);
    if (p)
        memset(p, 0, n * size);
    return p;
}

void *heap_caps_realloc(void *old, size_t size, uint32_t caps)
{
    if (!old)
        return heap_caps_malloc(size, caps);
    if (os_sram_size(old) || !(caps & (MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA)))
        return realloc(old, size);
    return 0;                           /* from PSRAM to SRAM: nobody asks for that */
}

/* The first of the choices that has room. */
void *heap_caps_malloc_prefer(size_t size, size_t num, ...)
{
    void *p = 0;
    va_list ap;
    va_start(ap, num);
    while (num-- && !p)
        p = heap_caps_malloc(size, va_arg(ap, uint32_t));
    va_end(ap);
    return p;
}

void *heap_caps_calloc_prefer(size_t n, size_t size, size_t num, ...)
{
    void *p = 0;
    va_list ap;
    va_start(ap, num);
    while (num-- && !p)
        p = heap_caps_calloc(n, size, va_arg(ap, uint32_t));
    va_end(ap);
    return p;
}

void *heap_caps_realloc_prefer(void *old, size_t size, size_t num, ...)
{
    void *p = 0;
    va_list ap;
    va_start(ap, num);
    while (num-- && !p)
        p = heap_caps_realloc(old, size, va_arg(ap, uint32_t));
    va_end(ap);
    return p;
}

void heap_caps_free(void *p)                        { free(p); }
size_t heap_caps_get_free_size(uint32_t caps)       { return os_sram_free(); }
uint32_t esp_get_free_internal_heap_size(void)      { return os_sram_free(); }

/* ---- events: handed to one function, in a thread of their own ---- */

struct event { esp_event_base_t base; int32_t id; void *data; };
static QueueHandle_t events;
static esp_event_handler_t event_fn;

static void event_task(void *arg)
{
    struct event e;
    for (;;)
        if (xQueueReceive(events, &e, portMAX_DELAY)) {
            event_fn(0, e.base, e.id, e.data);
            free(e.data);
        }
}

/* One handler for everything; base and id are not looked at. */
esp_err_t esp_event_handler_register(esp_event_base_t base, int32_t id, esp_event_handler_t fn, void *arg)
{
    if (event_fn)
        return ESP_ERR_INVALID_STATE;
    event_fn = fn;
    events = xQueueCreate(32, sizeof(struct event));
    return events && xTaskCreate(event_task, "wifi-event", 8192, 0, 20, 0) ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t esp_event_handler_unregister(esp_event_base_t base, int32_t id, esp_event_handler_t fn) { return ESP_OK; }

esp_err_t esp_event_post(esp_event_base_t base, int32_t id, const void *data, size_t size, TickType_t ticks)
{
    struct event e = { base, id, 0 };
    if (!events)
        return ESP_ERR_INVALID_STATE;
    if (size) {
        if (!(e.data = malloc(size)))
            return ESP_ERR_NO_MEM;
        memcpy(e.data, data, size);
    }
    if (xQueueSend(events, &e, ticks))
        return ESP_OK;
    free(e.data);
    return ESP_ERR_TIMEOUT;
}

/* ---- log ---- */

esp_log_level_t esp_log_default_level = ESP_LOG_ERROR;       /* wl_start() and "wifi LEVEL" set it */

void esp_log_writev(esp_log_level_t level, const char *tag, const char *format, va_list args)
{
    char line[200];
    if (level > esp_log_default_level)
        return;
    vsnprintf(line, sizeof(line), format, args);
    os_print(line);
}

void esp_log_write(esp_log_level_t level, const char *tag, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    esp_log_writev(level, tag, format, args);
    va_end(args);
}

/* What the ESP_LOGx macros become. */
void esp_log(esp_log_config_t config, const char *tag, const char *format, ...)
{
    char line[200];
    int n;
    va_list args;
    if (config.opts.log_level > esp_log_default_level)
        return;
    n = snprintf(line, sizeof(line) - 1, "%s: ", tag);
    va_start(args, format);
    vsnprintf(line + n, sizeof(line) - 1 - n, format, args);
    va_end(args);
    strcat(line, "\n");
    os_print(line);
}

void _esp_error_check_failed(esp_err_t err, const char *file, int line, const char *function, const char *what)
{
    printf("wifi: error 0x%x in %s (%s:%d): %s\n", err, function, file, line, what);
    abort();
}

void esp_log_level_set(const char *tag, esp_log_level_t level)  { }
uint32_t esp_log_timestamp(void)                                { return os_now() / 1000000; }

/* ---- interrupts: esp_adapter.c is compiled to call these ---- */

void nsk_route_interrupt(int cpu, uint32_t source, uint32_t id)     { os_irq_connect(id, source); }
void nsk_interrupt_handler(int id, void (*fn)(void *), void *arg)   { os_irq_handler(id, fn, arg); }
void nsk_interrupt_enable(uint32_t mask)    { for (int i = 0; i < 32; i++) if (mask >> i & 1) os_irq_enable(i, 1); }
void nsk_interrupt_disable(uint32_t mask)   { for (int i = 0; i < 32; i++) if (mask >> i & 1) os_irq_enable(i, 0); }
void nsk_interrupt_priority(int id, int priority)                   { }
void nsk_interrupt_type(int id, int type)                           { }

/* ---- the chip ---- */

int esp_clk_cpu_freq(void)          { return 320000000; }       /* rv_cpu_320mhz() */
int esp_clk_apb_freq(void)          { return 53333333; }
soc_xtal_freq_t rtc_clk_xtal_freq_get(void) { return SOC_XTAL_FREQ_40M; }
/* Microseconds per period of the 136 kHz RC clock, with 19 fraction bits.
 * For timing in the radio's sleep, which is not used. */
uint32_t esp_clk_slowclk_cal_get(void) { return (1000000ULL << RTC_CLK_CAL_FRACT) / 136000; }

/* pmu_init() calls this after power-on: the voltage reference is set to the
 * value measured in the factory. ESP-IDF measures it itself on chips without
 * one, with the CPU on the crystal; here they keep what the ROM has set. */
void esp_ocode_calib_init(void)
{
    unsigned version = efuse_ll_get_blk_version_major() * 100 + efuse_ll_get_blk_version_minor();
    if (version >= 1 && version < 5) {
        REGI2C_WRITE_MASK(I2C_ULP, I2C_ULP_EXT_CODE, efuse_ll_get_ocode());
        REGI2C_WRITE_MASK(I2C_ULP, I2C_ULP_IR_FORCE_CODE, 1);
    }
}

/* What ESP-IDF does for the radio before an application starts: the power
 * controller's normal settings, which also let the modem's clocks through,
 * and the sources of those clocks. Once, before the driver is started. */
void nsk_radio_power(void)
{
    os_lock();
    modem_lpcon_ll_enable_bus_clock(true);
    _modem_clock_ll_ungate();
    _modem_clock_ll_select_clock_source(SOC_MOD_CLK_XTAL);
    _regi2c_ctrl_ll_master_enable_clock(true);
    regi2c_ctrl_ll_master_configure_clock();
    pmu_init();
    os_unlock();
    modem_clock_select_lp_clock_source(PERIPH_WIFI_MODULE, MODEM_CLOCK_LPCLK_SRC_RC_SLOW, 0);
}

/* The modem's clocks ask for this one. It stays on. */
esp_err_t esp_clk_tree_manage_src(soc_module_clk_t clock, bool on, const esp_clk_tree_src_config_t *config)
{
    if (on && clock == SOC_MOD_CLK_PLL_F160M) {
        os_lock();
        clk_ll_bbpll_enable();
        _clk_gate_ll_ref_160m_clk_en(true);
        os_unlock();
    }
    return ESP_OK;
}

/* The address burnt into the chip is the station's; the others follow it. */
esp_err_t esp_read_mac(uint8_t *mac, esp_mac_type_t type)
{
    uint32_t low = efuse_ll_get_mac0(), high = efuse_ll_get_mac1();
    if (type > ESP_MAC_ETH)
        return ESP_ERR_NOT_SUPPORTED;
    for (int i = 0; i < 6; i++)
        mac[i] = i < 2 ? high >> (8 - 8 * i) : low >> (40 - 8 * i);
    mac[5] += type;
    return ESP_OK;
}

/* The chip does not sleep. */
esp_err_t esp_sleep_pd_config(esp_sleep_pd_domain_t domain, esp_sleep_pd_option_t option) { return ESP_OK; }
bool sleep_modem_wifi_modem_state_is_enabled(void)  { return false; }
bool sleep_modem_phy_link_enabled(void)             { return false; }
bool sleep_modem_phy_link_done(void)                { return false; }
void sleep_modem_do_phy_retention(bool restore, bool mac_link, uint8_t flags) { }
void *sleep_retention_find_link_by_id(int id)       { return 0; }
void regdma_link_set_write_wait_content(void *link, uint32_t value, uint32_t mask) { }
esp_err_t esp_deep_sleep_register_phy_hook(void (*fn)(void)) { return ESP_OK; }

/* ---- non-volatile storage: none, the driver is told so ---- */

esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *h)         { return ESP_ERR_NVS_NOT_INITIALIZED; }
void nvs_close(nvs_handle_t h)                                                      { }
esp_err_t nvs_commit(nvs_handle_t h)                                                { return ESP_ERR_NVS_INVALID_HANDLE; }
esp_err_t nvs_set_i8(nvs_handle_t h, const char *key, int8_t v)                     { return ESP_ERR_NVS_INVALID_HANDLE; }
esp_err_t nvs_get_i8(nvs_handle_t h, const char *key, int8_t *v)                    { return ESP_ERR_NVS_INVALID_HANDLE; }
esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t v)                    { return ESP_ERR_NVS_INVALID_HANDLE; }
esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *v)                   { return ESP_ERR_NVS_INVALID_HANDLE; }
esp_err_t nvs_set_u16(nvs_handle_t h, const char *key, uint16_t v)                  { return ESP_ERR_NVS_INVALID_HANDLE; }
esp_err_t nvs_get_u16(nvs_handle_t h, const char *key, uint16_t *v)                 { return ESP_ERR_NVS_INVALID_HANDLE; }
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *v, size_t n)    { return ESP_ERR_NVS_INVALID_HANDLE; }
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *v, size_t *n)         { return ESP_ERR_NVS_INVALID_HANDLE; }
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)                            { return ESP_ERR_NVS_INVALID_HANDLE; }

/* Nor are keys stored. */
psa_status_t psa_its_set(psa_storage_uid_t uid, uint32_t size, const void *data, psa_storage_create_flags_t flags) { return PSA_ERROR_NOT_SUPPORTED; }
psa_status_t psa_its_get(psa_storage_uid_t uid, uint32_t at, uint32_t size, void *data, size_t *length) { return PSA_ERROR_DOES_NOT_EXIST; }
psa_status_t psa_its_get_info(psa_storage_uid_t uid, struct psa_storage_info_t *info)   { return PSA_ERROR_DOES_NOT_EXIST; }
psa_status_t psa_its_remove(psa_storage_uid_t uid)                                      { return PSA_ERROR_DOES_NOT_EXIST; }

void __assert_func(const char *file, int line, const char *function, const char *what)
{
    printf("wifi: %s:%d: assertion failed: %s\n", file, line, what);
    abort();
}
