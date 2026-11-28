#pragma once
#include <stddef.h>
#include <stdint.h>
int usb_serial_jtag_write_bytes(const void *b, size_t n, uint32_t ticks);
