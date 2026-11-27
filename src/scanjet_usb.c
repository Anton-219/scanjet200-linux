#include "scanjet_usb.h"

#include <libusb.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __linux__
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#endif

static libusb_context *g_ctx = NULL;
static libusb_device_handle *g_handle = NULL;
static char g_error[512] = {0};
static int g_kind = SCANJET_USB_OK;

static int kind_of(int code)
{
    switch (code) {
    case LIBUSB_ERROR_ACCESS: return SCANJET_USB_ERR_ACCESS;
    case LIBUSB_ERROR_BUSY: return SCANJET_USB_ERR_BUSY;
    case LIBUSB_ERROR_NO_DEVICE:
    case LIBUSB_ERROR_NOT_FOUND: return SCANJET_USB_ERR_NOT_FOUND;
    default: return SCANJET_USB_ERR_OTHER;
    }
}

static void set_error_kind(const char *msg, int kind)
{
    snprintf(g_error, sizeof(g_error), "%s", msg);
    g_kind = kind;
}

static void set_error(const char *fmt, int code)
{
    g_kind = kind_of(code);
    if (code != 0) {
        snprintf(g_error, sizeof(g_error), "%s: %s (%d)", fmt, libusb_strerror(code), code);
    } else {
        snprintf(g_error, sizeof(g_error), "%s", fmt);
    }
}

const char *scanjet_usb_last_error(void)
{
    return g_error;
}

int scanjet_usb_last_kind(void)
{
    return g_kind;
}

int scanjet_usb_is_timeout(int code)
{
    return code == LIBUSB_ERROR_TIMEOUT;
}

int scanjet_usb_init(void)
{
    if (g_ctx) {
        return 0;
    }
    int rc = libusb_init(&g_ctx);
#ifdef __linux__
    if (rc != 0) {
        /* Containers without a usable sysfs: no enumeration, open /dev/bus/usb directly. */
        libusb_set_option(NULL, LIBUSB_OPTION_NO_DEVICE_DISCOVERY);
        rc = libusb_init(&g_ctx);
    }
#endif
    if (rc != 0) {
        set_error("libusb_init", rc);
        g_ctx = NULL;
        return rc;
    }
    libusb_set_option(g_ctx, LIBUSB_OPTION_LOG_LEVEL, LIBUSB_LOG_LEVEL_WARNING);
    return 0;
}

void scanjet_usb_exit(void)
{
    scanjet_usb_close();
    if (g_ctx) {
        libusb_exit(g_ctx);
        g_ctx = NULL;
    }
}

static void fill_string(libusb_device_handle *handle, uint8_t index, char *dst, size_t dst_len)
{
    memset(dst, 0, dst_len);
    if (handle == NULL || index == 0) {
        return;
    }
    libusb_get_string_descriptor_ascii(handle, index, (unsigned char *)dst, (int)dst_len - 1);
}


#ifdef __linux__
/* Linux port: find the scanner by reading device descriptors from /dev/bus/usb
 * (the first 18 bytes of each node). Works where libusb cannot enumerate. */
static int open_devnode_fd(uint8_t *bus, uint8_t *addr, int *errno_out)
{
    *errno_out = 0;
    DIR *buses = opendir("/dev/bus/usb");
    if (!buses) {
        *errno_out = errno;
        return -1;
    }
    struct dirent *b;
    int found = -1;
    while (found < 0 && (b = readdir(buses)) != NULL) {
        if (b->d_name[0] == '.') continue;
        char dpath[300];
        snprintf(dpath, sizeof(dpath), "/dev/bus/usb/%s", b->d_name);
        DIR *devs = opendir(dpath);
        if (!devs) continue;
        struct dirent *d;
        while ((d = readdir(devs)) != NULL) {
            if (d->d_name[0] == '.') continue;
            char path[600];
            snprintf(path, sizeof(path), "%s/%s", dpath, d->d_name);
            int fd = open(path, O_RDWR | O_CLOEXEC);
            if (fd < 0) {
                int ro = open(path, O_RDONLY | O_CLOEXEC);
                if (ro >= 0) {
                    uint8_t desc[18];
                    if (read(ro, desc, sizeof(desc)) == (ssize_t)sizeof(desc) &&
                        (desc[8] | desc[9] << 8) == SCANJET_VID && (desc[10] | desc[11] << 8) == SCANJET_PID)
                        *errno_out = EACCES; /* found, but not writable */
                    close(ro);
                }
                continue;
            }
            uint8_t desc[18];
            if (read(fd, desc, sizeof(desc)) == (ssize_t)sizeof(desc) &&
                (desc[8] | desc[9] << 8) == SCANJET_VID && (desc[10] | desc[11] << 8) == SCANJET_PID) {
                *bus = (uint8_t)atoi(b->d_name);
                *addr = (uint8_t)atoi(d->d_name);
                found = fd;
                break;
            }
            close(fd);
        }
        closedir(devs);
    }
    closedir(buses);
    return found;
}

static int g_wrapped_fd = -1;

static libusb_device_handle *open_via_devnode(void)
{
    uint8_t bus = 0, addr = 0;
    int err = 0;
    int fd = open_devnode_fd(&bus, &addr, &err);
    if (fd < 0) {
        if (err == EACCES)
            set_error_kind("scanner found in /dev/bus/usb but not writable (udev rule / LXC permissions)",
                           SCANJET_USB_ERR_ACCESS);
        return NULL;
    }
    (void)lseek(fd, 0, SEEK_SET); /* libusb reads the descriptors itself */
    libusb_device_handle *h = NULL;
    int rc = libusb_wrap_sys_device(g_ctx, (intptr_t)fd, &h);
    if (rc != 0) {
        close(fd);
        set_error("libusb_wrap_sys_device", rc);
        return NULL;
    }
    g_wrapped_fd = fd;
    return h;
}
#endif

int scanjet_usb_find(ScanjetDeviceInfo *info)
{
    if (!g_ctx) {
        int rc = scanjet_usb_init();
        if (rc != 0) {
            return rc;
        }
    }
    if (info == NULL) {
        set_error("info is NULL", 0);
        return -1;
    }
    memset(info, 0, sizeof(*info));
    g_error[0] = 0;
    g_kind = SCANJET_USB_OK;

    libusb_device **list = NULL;
    ssize_t count = libusb_get_device_list(g_ctx, &list);
    if (count < 0) {
        set_error("libusb_get_device_list", (int)count);
        return (int)count;
    }

    int found = -1;
    for (ssize_t i = 0; i < count; i++) {
        struct libusb_device_descriptor desc;
        int rc = libusb_get_device_descriptor(list[i], &desc);
        if (rc != 0) {
            continue;
        }
        if (desc.idVendor != SCANJET_VID || desc.idProduct != SCANJET_PID) {
            continue;
        }

        info->vendor_id = desc.idVendor;
        info->product_id = desc.idProduct;
        info->bcd_device = desc.bcdDevice;
        info->device_class = desc.bDeviceClass;
        info->num_configurations = desc.bNumConfigurations;
        info->bus = libusb_get_bus_number(list[i]);
        info->address = libusb_get_device_address(list[i]);

        libusb_device_handle *tmp = NULL;
        if (libusb_open(list[i], &tmp) == 0) {
            fill_string(tmp, desc.iManufacturer, info->manufacturer, sizeof(info->manufacturer));
            fill_string(tmp, desc.iProduct, info->product, sizeof(info->product));
            fill_string(tmp, desc.iSerialNumber, info->serial, sizeof(info->serial));
            libusb_close(tmp);
        }
        found = 0;
        break;
    }

    libusb_free_device_list(list, 1);
#ifdef __linux__
    if (found != 0) {
        libusb_device_handle *h = open_via_devnode();
        if (h) {
            struct libusb_device_descriptor desc;
            libusb_device *dev = libusb_get_device(h);
            if (libusb_get_device_descriptor(dev, &desc) == 0) {
                info->vendor_id = desc.idVendor;
                info->product_id = desc.idProduct;
                info->bcd_device = desc.bcdDevice;
                info->device_class = desc.bDeviceClass;
                info->num_configurations = desc.bNumConfigurations;
                info->bus = libusb_get_bus_number(dev);
                info->address = libusb_get_device_address(dev);
                fill_string(h, desc.iManufacturer, info->manufacturer, sizeof(info->manufacturer));
                fill_string(h, desc.iProduct, info->product, sizeof(info->product));
                fill_string(h, desc.iSerialNumber, info->serial, sizeof(info->serial));
                found = 0;
            }
            libusb_close(h);
            close(g_wrapped_fd);
            g_wrapped_fd = -1;
            return found;
        }
    }
#endif
    if (found != 0 && g_kind != SCANJET_USB_ERR_ACCESS) {
        set_error_kind("HP Scanjet 200 not found (03f0:1c05)", SCANJET_USB_ERR_NOT_FOUND);
    }
    return found;
}

const char *scanjet_usb_info_manufacturer(const ScanjetDeviceInfo *info)
{
    return info ? info->manufacturer : "";
}

const char *scanjet_usb_info_product(const ScanjetDeviceInfo *info)
{
    return info ? info->product : "";
}

const char *scanjet_usb_info_serial(const ScanjetDeviceInfo *info)
{
    return info ? info->serial : "";
}

/* Close a handle that was opened but never claimed (plus a wrapped devnode fd). */
static void drop_handle(void)
{
    libusb_close(g_handle);
    g_handle = NULL;
#ifdef __linux__
    if (g_wrapped_fd >= 0) {
        close(g_wrapped_fd);
        g_wrapped_fd = -1;
    }
#endif
}

int scanjet_usb_open(void)
{
    if (g_handle) {
        return 0;
    }
    if (!g_ctx) {
        int rc = scanjet_usb_init();
        if (rc != 0) {
            return rc;
        }
    }

    /* Like libusb_open_device_with_vid_pid, but keeps libusb_open's error so
     * "no permission" and "not connected" can be told apart. */
    int open_rc = LIBUSB_ERROR_NOT_FOUND;
    libusb_device **list = NULL;
    ssize_t count = libusb_get_device_list(g_ctx, &list);
    for (ssize_t i = 0; i < count && !g_handle; i++) {
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(list[i], &desc) != 0) continue;
        if (desc.idVendor != SCANJET_VID || desc.idProduct != SCANJET_PID) continue;
        open_rc = libusb_open(list[i], &g_handle);
        if (open_rc != 0) g_handle = NULL;
    }
    if (count >= 0) libusb_free_device_list(list, 1);
    g_error[0] = 0;
    g_kind = SCANJET_USB_OK;
#ifdef __linux__
    if (!g_handle) g_handle = open_via_devnode(); /* sets an error only if it found the scanner */
#endif
    if (!g_handle) {
        if (open_rc == LIBUSB_ERROR_ACCESS)
            set_error_kind("no permission to open the HP Scanjet 200 (udev rule?)", SCANJET_USB_ERR_ACCESS);
        else if (!g_error[0] && open_rc == LIBUSB_ERROR_NOT_FOUND)
            set_error_kind("HP Scanjet 200 not found (03f0:1c05)", SCANJET_USB_ERR_NOT_FOUND);
        else if (!g_error[0])
            set_error("cannot open HP Scanjet 200", open_rc);
        return -1;
    }

    libusb_set_auto_detach_kernel_driver(g_handle, 1);

    int cfg = 0;
    int rc = libusb_get_configuration(g_handle, &cfg);
    if (rc == 0 && cfg != 1) {
        rc = libusb_set_configuration(g_handle, 1);
        if (rc != 0 && rc != LIBUSB_ERROR_BUSY) {
            set_error("libusb_set_configuration", rc);
            drop_handle();
            return rc;
        }
    }

    rc = libusb_claim_interface(g_handle, 0);
    if (rc != 0) {
        if (rc == LIBUSB_ERROR_BUSY)
            set_error_kind("scanner is busy: another process has it open", SCANJET_USB_ERR_BUSY);
        else
            set_error("libusb_claim_interface", rc);
        drop_handle();
        return rc;
    }
    return 0;
}

void scanjet_usb_close(void)
{
    if (!g_handle) {
        return;
    }
    libusb_release_interface(g_handle, 0);
    libusb_close(g_handle);
    g_handle = NULL;
#ifdef __linux__
    if (g_wrapped_fd >= 0) {
        close(g_wrapped_fd);
        g_wrapped_fd = -1;
    }
#endif
}

int scanjet_usb_is_open(void)
{
    return g_handle != NULL;
}

int scanjet_usb_reset(void)
{
    if (!g_handle) {
        set_error("device not open", 0);
        return -1;
    }
    int rc = libusb_reset_device(g_handle);
    if (rc != 0 && rc != LIBUSB_ERROR_NOT_FOUND) {
        set_error("libusb_reset_device", rc);
        return rc;
    }
    // After reset the handle may still be valid; reclaim interface.
    libusb_set_auto_detach_kernel_driver(g_handle, 1);
    (void)libusb_set_configuration(g_handle, 1);
    rc = libusb_claim_interface(g_handle, 0);
    if (rc != 0) {
        set_error("claim after reset", rc);
        return rc;
    }
    return 0;
}

int scanjet_usb_control_in(uint8_t request, uint16_t value, uint16_t index,
                           uint8_t *data, uint16_t length, int timeout_ms)
{
    if (!g_handle) {
        set_error("device not open", 0);
        return -1;
    }
    int rc = libusb_control_transfer(
        g_handle,
        LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
        request, value, index, data, length, timeout_ms);
    if (rc < 0) {
        set_error("control IN", rc);
        return rc;
    }
    return rc;
}

int scanjet_usb_control_out(uint8_t request, uint16_t value, uint16_t index,
                            const uint8_t *data, uint16_t length, int timeout_ms)
{
    if (!g_handle) {
        set_error("device not open", 0);
        return -1;
    }
    int rc = libusb_control_transfer(
        g_handle,
        LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
        request, value, index, (uint8_t *)data, length, timeout_ms);
    if (rc < 0) {
        set_error("control OUT", rc);
        return rc;
    }
    return rc;
}

int scanjet_usb_bulk_in(uint8_t endpoint, uint8_t *data, int length,
                        int *transferred, int timeout_ms)
{
    if (!g_handle) {
        set_error("device not open", 0);
        return -1;
    }
    int n = 0;
    int rc = libusb_bulk_transfer(g_handle, endpoint, data, length, &n, timeout_ms);
    if (transferred) {
        *transferred = n;
    }
    if (rc != 0) {
        set_error("bulk IN", rc);
    }
    return rc;
}

int scanjet_usb_bulk_out(uint8_t endpoint, const uint8_t *data, int length,
                         int *transferred, int timeout_ms)
{
    if (!g_handle) {
        set_error("device not open", 0);
        return -1;
    }
    int n = 0;
    int rc = libusb_bulk_transfer(g_handle, endpoint, (uint8_t *)data, length, &n, timeout_ms);
    if (transferred) {
        *transferred = n;
    }
    if (rc != 0) {
        set_error("bulk OUT", rc);
    }
    return rc;
}

int scanjet_usb_interrupt_in(uint8_t endpoint, uint8_t *data, int length,
                             int *transferred, int timeout_ms)
{
    if (!g_handle) {
        set_error("device not open", 0);
        return -1;
    }
    int n = 0;
    int rc = libusb_interrupt_transfer(g_handle, endpoint, data, length, &n, timeout_ms);
    if (transferred) {
        *transferred = n;
    }
    if (rc != 0 && rc != LIBUSB_ERROR_TIMEOUT) {
        set_error("interrupt IN", rc);
    }
    return rc;
}

int scanjet_usb_list_endpoints(ScanjetEndpointInfo *out, int max_count)
{
    if (!g_handle || !out || max_count <= 0) {
        set_error("device not open", 0);
        return -1;
    }
    libusb_device *dev = libusb_get_device(g_handle);
    struct libusb_config_descriptor *cfg = NULL;
    int rc = libusb_get_active_config_descriptor(dev, &cfg);
    if (rc != 0) {
        set_error("libusb_get_active_config_descriptor", rc);
        return rc;
    }
    int n = 0;
    for (int i = 0; i < cfg->bNumInterfaces && n < max_count; i++) {
        const struct libusb_interface *iface = &cfg->interface[i];
        for (int a = 0; a < iface->num_altsetting && n < max_count; a++) {
            const struct libusb_interface_descriptor *alt = &iface->altsetting[a];
            for (int e = 0; e < alt->bNumEndpoints && n < max_count; e++) {
                const struct libusb_endpoint_descriptor *ep = &alt->endpoint[e];
                out[n].address = ep->bEndpointAddress;
                out[n].attributes = ep->bmAttributes;
                out[n].max_packet = ep->wMaxPacketSize;
                out[n].interval = ep->bInterval;
                n++;
            }
        }
    }
    libusb_free_config_descriptor(cfg);
    return n;
}
