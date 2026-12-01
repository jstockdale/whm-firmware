/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
esp_err_t whm_http_start(void);
esp_err_t whm_media_sync(const char *host);
void      whm_http_media_dirty(void);
/* (0.76.0-rc11) POST /stream/push's line for 'media status' */
void      whm_http_push_status_text(void);
esp_err_t whm_http_media_sha_cached(const char *name, char sha_out[65]);
esp_err_t whm_http_media_lookup(const char *name, char sha_out[65],
                                long *size);
/* PUT /media/<name> takes the write token ('http token'; 0.74.2 - 0.74.1
   opened a window with 'media recv'), up to this size */
#define WHM_UPLOAD_MAX (64u * 1024u * 1024u)
