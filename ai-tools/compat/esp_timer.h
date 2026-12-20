#pragma once
/* Disable ESP-IDF's optional per-layer profiler on NSK. */
static inline long long esp_timer_get_time(void) { return 0; }
