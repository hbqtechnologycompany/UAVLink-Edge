#include "h264_ref.h"

#include <stdbool.h>

#include "esp_h264_alloc.h"

/* Only the camera's single encoder owns this buffer. Keep the first allocation
 * for its lifetime so lwIP cannot fragment the DMA RAM during a profile switch. */
static void *reference;
static uint32_t capacity;
static bool reserve;
static bool in_use;

void uavlink_h264_reserve_reference(void)
{
    reserve = true;
}

void uavlink_h264_release_unused_reference(void)
{
    if (in_use) { return; }
    heap_caps_free(reference);
    reference = NULL;
    capacity = 0;
    reserve = false;
}

void *uavlink_h264_reference_malloc(uint32_t alignment, uint32_t n, uint32_t size,
                                     uint32_t *actual_size, uint32_t caps)
{
    if (reference && !in_use && (uint64_t)n * size <= capacity &&
            (uintptr_t)reference % alignment == 0 && (caps & MALLOC_CAP_INTERNAL)) {
        in_use = true;
        *actual_size = capacity;
        return reference;
    }
    void *ptr = esp_h264_aligned_malloc(alignment, n, size, actual_size, caps);
    if (ptr && reserve && !reference && (caps & MALLOC_CAP_INTERNAL)) {
        reference = ptr;
        capacity = *actual_size;
        in_use = true;
    }
    return ptr;
}

void uavlink_h264_reference_free(void *ptr)
{
    if (ptr && ptr == reference) { in_use = false; }
    else { heap_caps_free(ptr); }
}
