#pragma once
#include "esp_err.h"
void t_log(char lvl, const char *tag, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
#define ESP_LOGE(tag, ...) t_log('E', tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) t_log('W', tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) t_log('I', tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) t_log('D', tag, __VA_ARGS__)
