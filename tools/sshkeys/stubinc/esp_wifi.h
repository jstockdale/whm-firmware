#pragma once
#include <stdint.h>
#include "esp_err.h"
typedef struct { int8_t rssi; uint8_t ssid[33]; } wifi_ap_record_t;
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap);
