#pragma once
#include <stdint.h>
typedef struct dma_descriptor_s {
  uint32_t dw0;
  void *buffer;
  struct dma_descriptor_s *next;
} dma_descriptor_t;
