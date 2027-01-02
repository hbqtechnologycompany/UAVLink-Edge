#pragma once

#include "esp_h264_alloc.h"

/* Included only by esp_h264_enc_hw_param.c. Its one aligned malloc allocates
 * reference pixels. Other allocations and frees retain the vendor behavior. */
void *uavlink_h264_reference_malloc(uint32_t alignment, uint32_t n, uint32_t size,
                                     uint32_t *actual_size, uint32_t caps);
void uavlink_h264_reference_free(void *ptr);

#define esp_h264_aligned_malloc uavlink_h264_reference_malloc
#define heap_caps_free uavlink_h264_reference_free
