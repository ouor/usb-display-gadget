/*
 * stream_dl165.c — Raw `0xAF` DisplayLink DL-165 receiver with `poll()` coalescing.
 *
 * Tear-free frame coalescing strategy:
 *   - While `fb->has_dirty` is false, wait up to 50 ms for data.
 *   - Once dirty pixels arrive, keep draining chunks while more arrive within 3 ms.
 *   - Present as soon as EITHER:
 *       1) `fb->dirty_y2 >= fb->height` (bottom scanline arrived),
 *       2) 3 ms elapse with no further chunks (end of dirty burst), or
 *       3) 33 ms have elapsed since the last present (~30 fps floor).
 */

#include "stream_dl165.h"

#include <android/log.h>
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

#define LOG_TAG "DL165Android"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  LOG_TAG, __VA_ARGS__)

static void report_status(const dl165_fb_t *fb, uint32_t fps, const stream_host_t *host)
{
    char msg[64];
    if (fb->blanked) {
        snprintf(msg, sizeof(msg), "standby");
    } else {
        snprintf(msg, sizeof(msg), "live %u %u %u", fb->width, fb->height, fps);
    }
    host->set_status(host->ctx, msg);
}

void stream_run_dl165_session(int sock, const uint8_t probe[4],
                              dl165_proto_t *proto, dl165_fb_t *fb,
                              uint8_t *rx_buf, size_t rx_cap,
                              const stream_host_t *host)
{
    dl165_proto_feed_bulk(proto, probe, 4U);

    uint64_t last_present_ms = stream_monotonic_ms();
    uint64_t last_stat_ms = last_present_ms;
    uint32_t frames_this_sec = 0U;
    uint64_t bytes_this_sec = 4U;
    uint32_t shown_w = 0U;
    uint32_t shown_h = 0U;

    struct pollfd pfd;
    pfd.fd = sock;
    pfd.events = POLLIN;

    while (*host->running) {
        int timeout_ms = fb->has_dirty ? 3 : 50;
        int prc = poll(&pfd, 1, timeout_ms);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            LOGI("Stream poll error: %s", strerror(errno));
            break;
        }

        bool presented = false;
        if (prc == 0) {
            /* Quiet gap after a burst (or 50 ms idle): flush pending frame now. */
            if (fb->has_dirty) {
                surface_renderer_present(host->renderer, fb, false);
                dl165_fb_reset_dirty(fb);
                last_present_ms = stream_monotonic_ms();
                frames_this_sec++;
                presented = true;
            }
        } else {
            ssize_t n = recv(sock, rx_buf, rx_cap, 0);
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                    continue;
                }
                LOGI("Stream recv error: %s", strerror(errno));
                break;
            }
            if (n == 0) {
                LOGI("Stream closed by host");
                break;
            }

            bytes_this_sec += (uint64_t)n;
            dl165_proto_feed_bulk(proto, rx_buf, (size_t)n);

            uint64_t now = stream_monotonic_ms();
            bool hit_bottom = fb->has_dirty && (fb->dirty_y2 >= fb->height);
            bool overdue    = fb->has_dirty && (now - last_present_ms >= 33ULL);
            if (hit_bottom || overdue) {
                surface_renderer_present(host->renderer, fb, false);
                dl165_fb_reset_dirty(fb);
                last_present_ms = now;
                frames_this_sec++;
                presented = true;
            }
        }

        /* Re-present immediately on UI requests (contrast drag / screen rotation). */
        if (surface_renderer_consume_redraw(host->renderer) && !presented) {
            surface_renderer_present(host->renderer, fb, true);
            last_present_ms = stream_monotonic_ms();
        }

        /* Tell the UI about a new picture size at once so it can fit the view to it. */
        if (presented && (fb->width != shown_w || fb->height != shown_h)) {
            shown_w = fb->width;
            shown_h = fb->height;
            report_status(fb, frames_this_sec, host);
        }

        uint64_t now = stream_monotonic_ms();
        if (now - last_stat_ms >= 1000ULL) {
            double mbps = (double)bytes_this_sec / (1024.0 * 1024.0);
            if (bytes_this_sec > 0U || frames_this_sec > 0U) {
                LOGI("Stats: %ux%u blank=%d huff=%u base16=0x%x stride16=%u px=%llu unk=%llu fps=%u %.2f MiB/s",
                     fb->width, fb->height, fb->blanked ? 1 : 0,
                     proto->huff_entry_count, proto->base16_addr, proto->stride16_bytes,
                     (unsigned long long)proto->total_pixels_written,
                     (unsigned long long)proto->unknown_opcodes,
                     frames_this_sec, mbps);
            }
            report_status(fb, frames_this_sec, host);
            frames_this_sec = 0U;
            bytes_this_sec = 0U;
            last_stat_ms = now;
        }
    }
}
