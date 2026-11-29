/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE VIRTUAL FLEET: esp_attr.h - placement attributes. On the host there
 * is one memory: IRAM, DRAM, PSRAM (EXT_RAM_*) and RTC memory are all the
 * process's. Nothing here survives a virtual reboot (the firmware keeps
 * nothing in RTC memory). */
#pragma once
#define IRAM_ATTR
#define DRAM_ATTR
#define DRAM_STR(str) (str)
#define IRAM_DATA_ATTR
#define IRAM_BSS_ATTR
#define EXT_RAM_BSS_ATTR
#define EXT_RAM_NOINIT_ATTR
#define EXT_RAM_ATTR
#define RTC_DATA_ATTR
#define RTC_NOINIT_ATTR
#define RTC_RODATA_ATTR
#define RTC_IRAM_ATTR
#define RTC_FAST_ATTR
#define RTC_SLOW_ATTR
#define COREDUMP_DRAM_ATTR
#define WORD_ALIGNED_ATTR __attribute__((aligned(4)))
#define DMA_ATTR WORD_ALIGNED_ATTR
#define NOINLINE_ATTR __attribute__((noinline))
#define FORCE_INLINE_ATTR static inline __attribute__((always_inline))
#define __NOINIT_ATTR
#define TCM_IRAM_ATTR
#define TCM_DRAM_ATTR
#define FLASH_ATTR
#define IDF_DEPRECATED(REASON) __attribute__((deprecated(REASON)))
#define ESP_ATTR_DEPRECATED(REASON) IDF_DEPRECATED(REASON)
#ifndef BIT
#define BIT(nr) (1UL << (nr))
#endif
#ifndef BIT64
#define BIT64(nr) (1ULL << (nr))
#endif
