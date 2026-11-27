#pragma once
#include <stdint.h>
int64_t esp_timer_get_time(void);
#include <time.h>       /* newlib pulls it in via sys/time.h; glibc does not */
#include <sys/time.h>
