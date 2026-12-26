/*
 * ffs_usb.c — Linux USB FunctionFS descriptor registration & sysfs UDC helpers.
 */

#define _POSIX_C_SOURCE 200809L

#include "dl165_proto.h"
#include "ffs_usb.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/usb/ch9.h>
#include <linux/usb/functionfs.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/*
 * Our single vendor-specific interface has 1 Bulk OUT endpoint (EP 1 OUT,
 * 64B Full-Speed / 512B High-Speed).
 *
 * Linux `udl` (`drivers/gpu/drm/udl/udl_main.c:247`) submits all pixel URBs
 * specifically to Bulk OUT endpoint #1 (`usb_sndbulkpipe(udev, 1)`).
 */
static const struct usb_interface_descriptor g_intf_desc = {
    .bLength            = sizeof(struct usb_interface_descriptor),
    .bDescriptorType    = USB_DT_INTERFACE,
    .bInterfaceNumber   = 0,
    .bAlternateSetting  = 0,
    .bNumEndpoints      = 1,
    .bInterfaceClass    = USB_CLASS_VENDOR_SPEC,
    .bInterfaceSubClass = 0x00,
    .bInterfaceProtocol = 0x00,
    .iInterface         = 1,
};

typedef enum {
    /*
     * FUNCTIONFS_ALL_CTRL_RECIP is essential for DisplayLink `udl`:
     * Linux `udl` sends EDID reads (0xC0 / bRequest 0x02) and channel
     * select (0x40 / bRequest 0x12) with recipient = DEVICE (0x00),
     * not INTERFACE (0x01). Without this flag, composite.c stalls them
     * before they ever reach our ep0 loop!
     */
    DESCS_V2_ALL_CTRL,
    DESCS_V2,
    DESCS_V1, /* Older Android 3.x kernels */
} descs_format_t;

static size_t put_bytes(uint8_t *buf, size_t at, const void *src, size_t len)
{
    memcpy(&buf[at], src, len);
    return at + len;
}

static size_t put_u32(uint8_t *buf, size_t at, uint32_t v)
{
    v = FFS_CPU_TO_LE32(v);
    return put_bytes(buf, at, &v, sizeof(v));
}

static bool write_descs(int ep0_fd, descs_format_t format, bool vendor_desc)
{
    uint8_t vendor[DL165_VENDOR_DESC_SIZE];
    uint8_t buf[256];
    size_t n = 0U;
    const uint32_t count = vendor_desc ? 3U : 2U;

    dl165_build_vendor_desc(DL165_MAX_AREA, vendor);
    if (format == DESCS_V1) {
        n = put_u32(buf, n, FUNCTIONFS_DESCRIPTORS_MAGIC);
        n = put_u32(buf, n, 0U); /* length, filled in below */
    } else {
        n = put_u32(buf, n, FUNCTIONFS_DESCRIPTORS_MAGIC_V2);
        n = put_u32(buf, n, 0U);
        n = put_u32(buf, n, FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC |
                            (format == DESCS_V2_ALL_CTRL ? FUNCTIONFS_ALL_CTRL_RECIP : 0U));
    }
    n = put_u32(buf, n, count); /* full speed */
    n = put_u32(buf, n, count); /* high speed */
    for (int hs = 0; hs < 2; hs++) {
        const struct usb_endpoint_descriptor_no_audio ep_out = {
            .bLength          = sizeof(struct usb_endpoint_descriptor_no_audio),
            .bDescriptorType  = USB_DT_ENDPOINT,
            .bEndpointAddress = 1 | USB_DIR_OUT, /* EP 1 OUT */
            .bmAttributes     = USB_ENDPOINT_XFER_BULK,
            .wMaxPacketSize   = FFS_CPU_TO_LE16(hs ? 512 : 64),
        };
        n = put_bytes(buf, n, &g_intf_desc, sizeof(g_intf_desc));
        if (vendor_desc) {
            n = put_bytes(buf, n, vendor, sizeof(vendor));
        }
        n = put_bytes(buf, n, &ep_out, sizeof(ep_out));
    }
    (void)put_u32(buf, 4U, (uint32_t)n);
    return write(ep0_fd, buf, n) == (ssize_t)n;
}

/*
 * Offer the richest set first and fall back to what the kernel accepts:
 *   - The 0x5F vendor descriptor (DL-165 only) needs a patched kernel. Windows
 *     looks for it in the config descriptor to learn the largest mode.
 *   - V2 + FUNCTIONFS_ALL_CTRL_RECIP is needed for `udl.ko` device-recipient
 *     requests. GUD only uses USB_RECIP_INTERFACE, so it starts at plain V2.
 */
static bool register_descs(int ep0_fd, bool is_gud_mode, bool *out_vendor_desc)
{
    for (int vendor = is_gud_mode ? 0 : 1; vendor >= 0; vendor--) {
        for (int f = is_gud_mode ? DESCS_V2 : DESCS_V2_ALL_CTRL; f <= DESCS_V1; f++) {
            if (write_descs(ep0_fd, (descs_format_t)f, vendor != 0)) {
                fprintf(stderr, "[dl165d] Kernel took descriptor format %s%s\n",
                        f == DESCS_V1 ? "V1" : f == DESCS_V2 ? "V2" : "V2+ALL_CTRL_RECIP",
                        vendor ? " with 0x5F" : "");
                *out_vendor_desc = vendor != 0;
                return true;
            }
            if (errno != EINVAL && errno != ENOSYS) {
                return false;
            }
        }
    }
    return false;
}

/* Human-readable USB interface string descriptors (English US, 0x0409). */
#define STR_INTF_DL165 "FireHD10 DL-165 Display"
struct dl165_ffs_strings {
    struct usb_functionfs_strings_head header;
    struct {
        uint16_t code;
        const char str1[sizeof(STR_INTF_DL165)];
    } __attribute__((packed)) lang0;
} __attribute__((packed));

static const struct dl165_ffs_strings g_dl165_ffs_strings = {
    .header = {
        .magic      = FFS_CPU_TO_LE32(FUNCTIONFS_STRINGS_MAGIC),
        .length     = FFS_CPU_TO_LE32(sizeof(struct dl165_ffs_strings)),
        .str_count  = FFS_CPU_TO_LE32(1),
        .lang_count = FFS_CPU_TO_LE32(1),
    },
    .lang0 = {
        .code = FFS_CPU_TO_LE16(0x0409),
        .str1 = STR_INTF_DL165,
    },
};

#define STR_INTF_GUD "FireHD10 GUD Display"
struct gud_ffs_strings {
    struct usb_functionfs_strings_head header;
    struct {
        uint16_t code;
        const char str1[sizeof(STR_INTF_GUD)];
    } __attribute__((packed)) lang0;
} __attribute__((packed));

static const struct gud_ffs_strings g_gud_ffs_strings = {
    .header = {
        .magic      = FFS_CPU_TO_LE32(FUNCTIONFS_STRINGS_MAGIC),
        .length     = FFS_CPU_TO_LE32(sizeof(struct gud_ffs_strings)),
        .str_count  = FFS_CPU_TO_LE32(1),
        .lang_count = FFS_CPU_TO_LE32(1),
    },
    .lang0 = {
        .code = FFS_CPU_TO_LE16(0x0409),
        .str1 = STR_INTF_GUD,
    },
};

int ffs_write_sysfs(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) {
        fprintf(stderr, "[dl165d] Failed to open %s: %s\n", path, strerror(errno));
        return -1;
    }
    size_t len = strlen(value);
    ssize_t w = write(fd, value, len);
    int saved_err = errno;
    close(fd);
    if (w < 0 || (size_t)w != len) {
        fprintf(stderr, "[dl165d] Failed to write '%s' to %s: %s\n",
                value, path, strerror(saved_err));
        return -1;
    }
    return 0;
}

int ffs_open_and_register(const char *ffs_dir, bool is_gud_mode,
                          int *out_ep0_fd, int *out_ep1_fd,
                          char *out_ep1_path, size_t ep1_path_cap,
                          bool *out_vendor_desc)
{
    char ep0_path[256];
    snprintf(ep0_path, sizeof(ep0_path), "%s/ep0", ffs_dir);
    snprintf(out_ep1_path, ep1_path_cap, "%s/ep1", ffs_dir);

    int ep0_fd = open(ep0_path, O_RDWR);
    if (ep0_fd < 0) {
        fprintf(stderr, "[dl165d] Cannot open %s: %s\n", ep0_path, strerror(errno));
        fprintf(stderr, "[dl165d] Hint: run scripts/setup_dummy_gadget.sh first.\n");
        return -1;
    }

    if (!register_descs(ep0_fd, is_gud_mode, out_vendor_desc)) {
        perror("[dl165d] write(ep0 descriptors)");
        close(ep0_fd);
        return -1;
    }

    const void *strs = is_gud_mode ? (const void *)&g_gud_ffs_strings
                                   : (const void *)&g_dl165_ffs_strings;
    size_t strs_len = is_gud_mode ? sizeof(g_gud_ffs_strings)
                                  : sizeof(g_dl165_ffs_strings);
    if (write(ep0_fd, strs, strs_len) != (ssize_t)strs_len) {
        perror("[dl165d] write(ep0 strings)");
        close(ep0_fd);
        return -1;
    }
    fprintf(stderr, "[dl165d] Registered FunctionFS descriptors on %s (proto=%s)\n",
            ep0_path, is_gud_mode ? "gud" : "dl165");

    int ep1_fd = open(out_ep1_path, O_RDONLY);
    if (ep1_fd < 0) {
        fprintf(stderr, "[dl165d] Cannot open %s: %s\n", out_ep1_path, strerror(errno));
        close(ep0_fd);
        return -1;
    }

    *out_ep0_fd = ep0_fd;
    *out_ep1_fd = ep1_fd;
    return 0;
}

void ffs_reopen_ep1(int *ep1_fd, const char *ep1_path,
                    pthread_mutex_t *fd_lock,
                    const volatile sig_atomic_t *running)
{
    if (!ep1_path || (running && *running == 0)) {
        return;
    }
    pthread_mutex_lock(fd_lock);
    int old_fd = *ep1_fd;
    *ep1_fd = -1;
    pthread_mutex_unlock(fd_lock);
    if (old_fd >= 0) {
        close(old_fd);
    }

    int new_fd = open(ep1_path, O_RDONLY);
    if (new_fd < 0) {
        return;
    }
    if (running && *running == 0) {
        close(new_fd);
        return;
    }
    pthread_mutex_lock(fd_lock);
    *ep1_fd = new_fd;
    pthread_mutex_unlock(fd_lock);
}

void ffs_join_reader(pthread_t tid, const atomic_bool *done)
{
    while (!atomic_load(done)) {
        (void)pthread_kill(tid, SIGUSR1);
        struct timespec ts = {0, 5 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    pthread_join(tid, NULL);
}

void ffs_unbind_udc(const char *udc_file, const char *udc_name)
{
    if (!udc_file) {
        return;
    }
    /* Android's `android_usb/android0/enable` disables with "0"; configfs UDC uses "\n". */
    const char *unbind_val = (udc_name && strcmp(udc_name, "1") == 0) ? "0" : "\n";
    fprintf(stderr, "[dl165d] Unbinding UDC...\n");
    (void)ffs_write_sysfs(udc_file, unbind_val);
}
