/*
 * dl165_internal.h — Private helpers shared across the `core/dl165_*.c` modules.
 *
 * Not part of the public API (`dl165_proto.h`). Hot per-pixel VRAM helpers
 * live here as `static inline` so splitting `dl165_proto.c` into focused
 * translation units (VRAM/registers, EP0, Huffman, bulk FSM) adds zero
 * function-call overhead in the pixel inner loop.
 */

#ifndef DL165_INTERNAL_H
#define DL165_INTERNAL_H

#include "dl165_proto.h"

/*
 * Translate a 24-bit device address inside the active front window into a
 * packed RGB565 byte offset inside `fb`. Returns `fb->pixel_cap * 2` if
 * outside the active front window or inside stride padding.
 */
static inline uint32_t dl165_fb_offset(const dl165_proto_t *proto, uint32_t dev_addr)
{
    if (!proto->fb || dev_addr < proto->base16_addr) {
        return proto->fb ? (uint32_t)(proto->fb->pixel_cap * 2U) : 0U;
    }
    uint32_t rel = dev_addr - proto->base16_addr;
    if (proto->stride16_bytes > 0U &&
        proto->stride16_bytes != proto->fb->width * 2U) {
        uint32_t y = rel / proto->stride16_bytes;
        uint32_t x_byte = rel % proto->stride16_bytes;
        if (x_byte >= proto->fb->width * 2U) {
            return (uint32_t)(proto->fb->pixel_cap * 2U); /* Ignore stride pad */
        }
        return y * (proto->fb->width * 2U) + x_byte;
    }
    return rel;
}

static inline bool dl165_addr_in_front_window(const dl165_proto_t *proto, uint32_t dev_addr)
{
    if (!proto->fb || dev_addr < proto->base16_addr) {
        return false;
    }
    uint32_t stride = (proto->stride16_bytes > 0U)
        ? proto->stride16_bytes
        : (proto->fb->width * 2U);
    uint64_t win_bytes = (uint64_t)stride * (uint64_t)proto->fb->height;
    return (uint64_t)(dev_addr - proto->base16_addr) < win_bytes;
}

/* Implemented in core/dl165_vram.c */
void dl165_vram_write_pixels(dl165_proto_t *proto, uint32_t dev_addr,
                             const uint16_t *src, uint32_t count);

/* Store the pixels collected by dl165_span_put(). Call before anything that reads VRAM. */
static inline void dl165_span_flush(dl165_proto_t *proto)
{
    if (proto->span_count > 0U) {
        dl165_vram_write_pixels(proto, proto->span_addr, proto->span, proto->span_count);
        proto->span_count = 0U;
    }
}

/* Queue one pixel; consecutive pixels are stored together, one row at a time. */
static inline void dl165_span_put(dl165_proto_t *proto, uint32_t dev_addr, uint16_t rgb565)
{
    if (proto->span_count == DL165_SPAN_MAX ||
        (proto->span_count > 0U && dev_addr != proto->span_addr + proto->span_count * 2U)) {
        dl165_span_flush(proto);
    }
    if (proto->span_count == 0U) {
        proto->span_addr = dev_addr;
    }
    proto->span[proto->span_count++] = rgb565;
}

void dl165_vram_fill_pixels(dl165_proto_t *proto, uint32_t dev_addr,
                            uint16_t rgb565, uint32_t count);
void dl165_vram_copy_pixels(dl165_proto_t *proto, uint32_t dst_addr,
                            uint32_t src_addr, uint32_t count);
void dl165_apply_register_write(dl165_proto_t *proto, uint8_t reg, uint8_t val);

/* Implemented in core/dl165_huffman.c */
void dl165_huff_feed_header_byte(dl165_proto_t *proto, uint8_t b);
void dl165_huff_feed_entry_byte(dl165_proto_t *proto, uint8_t b);
void dl165_huff_feed_comp8_byte(dl165_proto_t *proto, uint8_t b);
size_t dl165_huff_feed_comp16(dl165_proto_t *proto, const uint8_t *data, size_t len);

#endif /* DL165_INTERNAL_H */
