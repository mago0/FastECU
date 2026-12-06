// SPDX-License-Identifier: GPL-3.0-only
#ifndef FASTECU_OBDX_CODEC_FFI_H
#define FASTECU_OBDX_CODEC_FFI_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    uint32_t kind;
    uint32_t id;
    uint8_t command;
    uint8_t error;
    uint16_t length;
    uint8_t data[4096];
} ObdxDecoded;
// Negative return values are errors. No output buffer is changed on failure.
// All non-null pointers must address allocations of the specified lengths.
int32_t obdx_encode_frame(uint8_t, const uint8_t *, size_t, uint8_t *, size_t);
int32_t obdx_encode_can(uint32_t, const uint8_t *, size_t, uint8_t *, size_t);
// Fixed ECU, read service and page size; addresses must be aligned and inside the 2 MiB ROM.
int32_t obdx_encode_lf79103p_page(uint32_t, uint8_t *, size_t);
int32_t obdx_frame_size(const uint8_t *, size_t);
int32_t obdx_decode(const uint8_t *, size_t, ObdxDecoded *);
#ifdef __cplusplus
}
#endif
#endif
