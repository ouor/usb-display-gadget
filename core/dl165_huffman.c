/*
 * dl165_huffman.c — DisplayLink DL-1x5 Huffman table loader & bit-stream decoder.
 *
 * Used by Windows 11 DisplayLink (`11.5+`):
 *   - `0xAF 0xE0`: uploads up to 512 binary-tree nodes (9 bytes per node)
 *   - `0xAF 0x70` (WRITECOMP8): skips 8-bit low-plane Huffman bits cleanly
 *   - `0xAF 0x78` (WRITECOMP16): LSB-first delta RGB565 pixel decompression
 */

#include "dl165_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * `0x70 WRITECOMP8`: skip Huffman-compressed 8-bit plane bits cleanly so the
 * stream stays synchronized in 24-bit color modes.
 */
void dl165_huff_feed_comp8_byte(dl165_proto_t *proto, uint8_t b)
{
    if (proto->huff_entry_count == 0U || proto->comp_table_idx >= proto->huff_entry_count) {
        proto->state = PARSE_WAIT_PREFIX;
        return;
    }
    for (uint8_t bit_pos = 0U; bit_pos < 8U && proto->pixels_left > 0U; bit_pos++) {
        uint8_t bit = (uint8_t)((b >> bit_pos) & 1U);
        uint16_t next = proto->huff_table[proto->comp_table_idx][bit].jump;
        proto->comp_table_idx = next;
        if (next == 0U) {
            proto->pixels_left--;
        } else if (next >= proto->huff_entry_count) {
            proto->state = PARSE_WAIT_PREFIX;
            return;
        }
    }
    if (proto->pixels_left == 0U) {
        proto->state = PARSE_WAIT_PREFIX;
    }
}

#define HUFF_ROOT 8U   /* 0x78 pixels start at this node */

/* Precompute the walk from `start` for every value of the next `bits` bits. */
static void build_table(const dl165_proto_t *proto, uint32_t *table, uint32_t start, uint32_t bits)
{
    for (uint32_t v = 0U; v < (1U << bits); v++) {
        uint16_t color = 0U;
        uint32_t node = start;
        uint32_t used = 0U;
        while (used < bits && node != 0U) {
            dl165_huff_branch_t br = proto->huff_table[node][(v >> used) & 1U];
            color = (uint16_t)(color + br.color);
            node = br.jump;
            used++;
        }
        table[v] = (uint32_t)color | (node << 16) | (used << 28);
    }
}

static void prepare_lut(dl165_proto_t *proto)
{
    if (!proto->huff_lut) {
        proto->huff_lut = malloc(sizeof(*proto->huff_lut));
        if (!proto->huff_lut) {
            return; /* The bit-by-bit path still works. */
        }
    }
    memset(proto->huff_lut->node_ready, 0, sizeof(proto->huff_lut->node_ready));
    build_table(proto, proto->huff_lut->root, HUFF_ROOT, DL165_HUFF_ROOT_BITS);
    proto->huff_lut_valid = true;
}

static inline uint32_t lookup(const dl165_proto_t *proto, uint32_t node, uint32_t window)
{
    dl165_huff_lut_t *lut = proto->huff_lut;
    if (node == HUFF_ROOT) {
        return lut->root[window & ((1U << DL165_HUFF_ROOT_BITS) - 1U)];
    }
    if (!lut->node_ready[node]) {
        build_table(proto, lut->node[node], node, DL165_HUFF_NODE_BITS);
        lut->node_ready[node] = true;
    }
    return lut->node[node][window & ((1U << DL165_HUFF_NODE_BITS) - 1U)];
}

/*
 * `0x78 WRITECOMP16`: Windows DisplayLink Huffman-compressed RGB565.
 *
 * Walks the binary Huffman tree loaded by `0xAF 0xE0` starting at node 8.
 * Bits are read LSB-first from each byte. Every edge adds a 16-bit delta
 * to `comp_accum`; reaching `jump == 0` emits the accumulated RGB565 pixel
 * and restarts at node 8. Remaining bits in the last byte after
 * `pixels_left == 0` are padding and discarded.
 *
 * Consumes up to `len` (> 0) bytes and returns how many it used. A pixel cut
 * off by the end of `data` resumes from `comp_table_idx` on the next call.
 */
size_t dl165_huff_feed_comp16(dl165_proto_t *proto, const uint8_t *data, size_t len)
{
    if (proto->huff_entry_count == 0U || proto->comp_table_idx >= proto->huff_entry_count) {
        proto->state = PARSE_WAIT_PREFIX;
        return 1U;
    }
    if (!proto->huff_lut_valid) {
        prepare_lut(proto);
    }

    /* A command is at most DL165_SPAN_MAX pixels, so its output always fits in the span. */
    dl165_span_flush(proto);
    uint16_t *out = proto->span;
    uint16_t *const out_end = out + proto->pixels_left;
    const size_t total_bits = len * 8U;
    /* Table lookups load 4 bytes at a time; the last few bytes are walked bit by bit. */
    const size_t fast_bits = (proto->huff_lut_valid && len >= 4U) ? (len - 3U) * 8U : 0U;
    size_t pos = 0U;
    uint16_t accum = proto->comp_accum;
    uint32_t node = proto->comp_table_idx;

    while (out < out_end && pos < total_bits) {
        if (pos < fast_bits) {
            const uint8_t *p = &data[pos >> 3];
            uint32_t window;
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
            memcpy(&window, p, sizeof(window));
#else
            window = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                     ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
#endif
            /* At least 25 valid bits remain after the shift: enough for two lookups. */
            window >>= pos & 7U;
            for (int i = 0; i < 2 && out < out_end; i++) {
                uint32_t e = lookup(proto, node, window);
                uint32_t used = e >> 28;
                accum = (uint16_t)(accum + e);
                node = (e >> 16) & 0xFFFU;
                window >>= used;
                pos += used;
                if (node == 0U) {
                    *out++ = accum;
                    node = HUFF_ROOT;
                }
            }
        } else {
            dl165_huff_branch_t br = proto->huff_table[node][(data[pos >> 3] >> (pos & 7U)) & 1U];
            accum = (uint16_t)(accum + br.color);
            node = br.jump;
            pos++;
            if (node == 0U) {
                *out++ = accum;
                node = HUFF_ROOT;
            }
        }
    }

    const uint32_t written = (uint32_t)(out - proto->span);
    const uint32_t left = proto->pixels_left - written;
    proto->span_addr = proto->cur_addr;
    proto->span_count = written;
    proto->total_pixels_written += written;
    proto->pixels_left = left;
    proto->cur_addr += written * 2U;
    proto->comp_accum = accum;
    proto->comp_table_idx = (uint16_t)node;
    if (left == 0U) {
        proto->state = PARSE_WAIT_PREFIX;
    }
    return (pos + 7U) >> 3;
}

/* `0xAF 0xE0 <magic:BE32> <pad:BE16> <count:BE16> <count * 9 bytes>` header. */
void dl165_huff_feed_header_byte(dl165_proto_t *proto, uint8_t b)
{
    proto->huff_lut_valid = false;
    proto->huff_hdr[proto->huff_hdr_pos++] = b;
    if (proto->huff_hdr_pos < 8U) {
        return;
    }

    uint16_t entry_count = (uint16_t)(((uint16_t)proto->huff_hdr[6] << 8) |
                                      (uint16_t)proto->huff_hdr[7]);
    if (entry_count == 0U) {
        proto->huff_entry_count = 0U;
        proto->state = PARSE_WAIT_PREFIX;
    } else if (entry_count <= DL165_HUFF_MAX_ENTRIES) {
        proto->huff_entry_count = entry_count;
        proto->huff_cur_entry = 0U;
        proto->huff_entry_pos = 0U;
        proto->state = PARSE_HUFF_ENTRIES;
        fprintf(stderr, "[dl165] Loading Huffman table (%u entries)...\n", entry_count);
    } else {
        /* Guard against bogus huge counts by skipping safely. */
        uint32_t safe_count = (entry_count > 4096U) ? 0U : (uint32_t)entry_count;
        proto->huff_entry_count = 0U;
        proto->skip_bytes_left = safe_count * 9U;
        proto->state = (proto->skip_bytes_left > 0U) ? PARSE_SKIP_BYTES : PARSE_WAIT_PREFIX;
    }
}

/* Consume 9-byte packed binary-tree entries for `0xAF 0xE0`. */
void dl165_huff_feed_entry_byte(dl165_proto_t *proto, uint8_t b)
{
    proto->huff_entry_buf[proto->huff_entry_pos++] = b;
    if (proto->huff_entry_pos < 9U) {
        return;
    }

    const uint8_t *e = proto->huff_entry_buf;
    uint16_t color_a = (uint16_t)(((uint16_t)e[0] << 8) | e[1]);
    uint16_t jump_a  = (uint16_t)((((uint16_t)e[3] & 0x1FU) << 4) | ((uint16_t)e[4] >> 4));
    uint16_t color_b = (uint16_t)(((uint16_t)e[5] << 8) | e[6]);
    uint16_t jump_b  = (uint16_t)((((uint16_t)e[8] & 0x1FU) << 4) | ((uint16_t)e[4] & 0x0FU));

    if (jump_a >= proto->huff_entry_count) jump_a = 0U;
    if (jump_b >= proto->huff_entry_count) jump_b = 0U;

    proto->huff_table[proto->huff_cur_entry][0].color = color_a;
    proto->huff_table[proto->huff_cur_entry][0].jump  = jump_a;
    proto->huff_table[proto->huff_cur_entry][1].color = color_b;
    proto->huff_table[proto->huff_cur_entry][1].jump  = jump_b;

    proto->huff_entry_pos = 0U;
    proto->huff_cur_entry++;
    if (proto->huff_cur_entry >= proto->huff_entry_count) {
        proto->state = PARSE_WAIT_PREFIX;
    }
}
