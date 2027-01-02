#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Enable before opening the HD encoder, while internal DMA RAM is contiguous. */
void uavlink_h264_reserve_reference(void);
void uavlink_h264_release_unused_reference(void);

#ifdef __cplusplus
}
#endif
