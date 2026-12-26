/*
 * daemon_backend.h — Protocol-agnostic backend interface for `dl165d`.
 *
 * Allows `dl165d.c`'s main EP0 event loop and shutdown sequence to drive either
 * the DisplayLink DL-165 (`udl`) backend or the GUD (`drm_gud`) backend without
 * `if (is_gud_mode)` branches or mixed per-protocol state structs.
 */

#ifndef DAEMON_BACKEND_H
#define DAEMON_BACKEND_H

#include <linux/usb/ch9.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>

#include "framebuffer.h"
#include "tcp_bridge.h"

/* Shared resources handed to a protocol backend at creation time. */
typedef struct {
    int                          ep0_fd;
    int                          ep1_fd;
    const char                  *ep1_path;
    dl165_fb_t                  *fb;
    dl165_shm_t                 *shm;
    tcp_bridge_t                *bridge;
    uint16_t                     width;
    uint16_t                     height;
    bool                         verbose;
    bool                         vendor_desc; /* 0x5F is in the USB config descriptor */
    const char                  *udc_file;    /* May be NULL */
    const char                  *udc_name;    /* May be NULL */
    void                       (*show_app)(void); /* Bring the receiver app to the front */
    const volatile sig_atomic_t *running;
} daemon_env_t;

typedef struct daemon_backend daemon_backend_t;

typedef struct {
    /* Spawn the EP1 bulk reader thread. Returns 0 on success, -1 on error. */
    int  (*start)(daemon_backend_t *self);

    /* Handle a `FUNCTIONFS_SETUP` USB EP0 control request. */
    void (*on_setup)(daemon_backend_t *self, const struct usb_ctrlrequest *req);

    /* Optional hook called on `FUNCTIONFS_ENABLE`. */
    void (*on_enable)(daemon_backend_t *self);

    /* Optional hook called on `FUNCTIONFS_RESUME`. */
    void (*on_resume)(daemon_backend_t *self);

    /*
     * Called on `FUNCTIONFS_UNBIND`, `DISABLE`, or `SUSPEND` to clear screen.
     * After a suspend the host goes on where it stopped; otherwise it starts over.
     */
    void (*on_disconnect)(daemon_backend_t *self, bool suspended);

    /* Wake any condition variables before unbinding UDC on shutdown. */
    void (*notify_shutdown)(daemon_backend_t *self);

    /* Close EP1, join reader thread, log stats, and free backend state. */
    void (*stop_and_destroy)(daemon_backend_t *self);
} daemon_backend_ops_t;

struct daemon_backend {
    const daemon_backend_ops_t *ops;
};

#endif /* DAEMON_BACKEND_H */
