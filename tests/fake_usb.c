/*
 * Simulated HP Scanjet 200 behind the scanjet_usb_* API — for tests without hardware.
 *
 * Models just enough of the GL848+: register file (low + high bank), capture start
 * on 0x0F=0xFF using the patched LINCNT, status 0x100 / 0x101, bulk frame data with
 * per-column dark level and sensitivity (so calibration has something to remove),
 * lamp switch (0x03 bit 4) and carriage parking.
 *
 * env: FAKE_SPL (samples per line, default 2580 = 300 dpi pass)
 *      FAKE_PATTERN white | page (default page)
 *      FAKE_LOG=1 (print LINCNT/FEEDL at capture start)
 *      FAKE_SCAN_LOG=path (append one line per capture: lines lamp feed)
 *      FAKE_FAIL not_found | busy | access (opening the scanner fails like that)
 *      FAKE_SHORT=1 (the data stream stops at half the frame)
 */
#include "scanjet_usb.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ERR_TIMEOUT (-7)

static int g_open = 0;
static uint8_t regs[0x200];
static int scanning = 0;
static long frame_bytes = 0, produced = 0, pending = 0;
static int expect_ahb = 0;
static int park_countdown = 0;
static int spl = 2580;
static int white_sheet = 0;
static int lamp_on_at_start = 1;

static int g_kind = SCANJET_USB_OK;
static const char *g_msg = "fake error";

const char *scanjet_usb_last_error(void) { return g_msg; }
int scanjet_usb_last_kind(void) { return g_kind; }

/* FAKE_FAIL: make find/open fail with a given error class */
static int fake_fail(void)
{
    const char *f = getenv("FAKE_FAIL");
    if (!f || !*f) return 0;
    if (!strcmp(f, "not_found")) g_kind = SCANJET_USB_ERR_NOT_FOUND, g_msg = "HP Scanjet 200 not found (03f0:1c05)";
    else if (!strcmp(f, "busy")) g_kind = SCANJET_USB_ERR_BUSY, g_msg = "scanner is busy: another process has it open";
    else if (!strcmp(f, "access")) g_kind = SCANJET_USB_ERR_ACCESS, g_msg = "no permission to open the HP Scanjet 200";
    else return 0;
    return 1;
}
int scanjet_usb_is_timeout(int code) { return code == ERR_TIMEOUT; }

int scanjet_usb_init(void)
{
    const char *s = getenv("FAKE_SPL");
    if (s) spl = atoi(s);
    const char *p = getenv("FAKE_PATTERN");
    white_sheet = p && !strcmp(p, "white");
    return 0;
}

void scanjet_usb_exit(void) { g_open = 0; }

int scanjet_usb_find(ScanjetDeviceInfo *info)
{
    memset(info, 0, sizeof(*info));
    if (fake_fail() && g_kind != SCANJET_USB_ERR_BUSY) return -1;
    info->vendor_id = SCANJET_VID;
    info->product_id = SCANJET_PID;
    info->bcd_device = 0x0100;
    info->bus = 1;
    info->address = 7;
    strcpy(info->manufacturer, "Hewlett-Packard");
    strcpy(info->product, "HP Scanjet 200 (simulated)");
    strcpy(info->serial, "FAKE0001");
    return 0;
}

const char *scanjet_usb_info_manufacturer(const ScanjetDeviceInfo *i) { return i->manufacturer; }
const char *scanjet_usb_info_product(const ScanjetDeviceInfo *i) { return i->product; }
const char *scanjet_usb_info_serial(const ScanjetDeviceInfo *i) { return i->serial; }

int scanjet_usb_open(void)
{
    if (fake_fail()) return -1;
    g_open = 1;
    return 0;
}

void scanjet_usb_close(void) { g_open = 0; }
int scanjet_usb_is_open(void) { return g_open; }
int scanjet_usb_reset(void) { return 0; }

static uint8_t status_100(void)
{
    if (scanning && produced < frame_bytes) return 0x33;
    return 0xb2;
}

static uint8_t status_101(void)
{
    if (scanning) return 0x01; /* moving, off home */
    if (park_countdown > 0) {
        park_countdown--;
        return 0x01;
    }
    return 0x08;
}

int scanjet_usb_control_in(uint8_t request, uint16_t value, uint16_t index,
                           uint8_t *data, uint16_t length, int timeout_ms)
{
    if (!g_open) return -1;
    memset(data, 0, length);
    if (request == 0x04 && (value & 0xff) == 0x8e && length == 2) {
        uint16_t addr = (uint16_t)((index - 0x22) >> 8) | (value & 0x100);
        uint8_t v = addr == 0x100 ? status_100() : addr == 0x101 ? status_101() : regs[addr & 0x1ff];
        if (addr == 0x00) v = 0x01;
        data[0] = v;
        data[1] = 0x55;
        return 2;
    }
    return length;
}

static void start_capture(void)
{
    uint32_t lines = (uint32_t)regs[0x25] << 16 | regs[0x26] << 8 | regs[0x27];
    uint32_t feed = (uint32_t)regs[0x3d] << 16 | regs[0x3e] << 8 | regs[0x3f];
    lamp_on_at_start = (regs[0x03] & 0x10) != 0;
    frame_bytes = (long)lines * spl * 2;
    produced = 0;
    pending = 0;
    scanning = 1;
    if (getenv("FAKE_LOG"))
        fprintf(stderr, "[fake] capture: LINCNT=%u FEEDL=%u lamp=%s\n", lines, feed, lamp_on_at_start ? "on" : "off");
    const char *log = getenv("FAKE_SCAN_LOG");
    if (log) {
        FILE *f = fopen(log, "a");
        if (f) {
            fprintf(f, "%u %d %u\n", lines, lamp_on_at_start, feed);
            fclose(f);
        }
    }
}

int scanjet_usb_control_out(uint8_t request, uint16_t value, uint16_t index,
                            const uint8_t *data, uint16_t length, int timeout_ms)
{
    if (!g_open) return -1;
    if (request == 0x04 && (value & 0xff) == 0x83) {
        uint16_t bank = value & 0x100;
        for (int i = 0; i + 1 < length; i += 2) {
            uint16_t addr = bank | data[i];
            regs[addr] = data[i + 1];
            if (addr == 0x0f && data[i + 1] == 0xff) start_capture();
            if (addr == 0x01 && data[i + 1] == 0xc0 && scanning) {
                scanning = 0; /* SCAN dropped → carriage returns */
                park_countdown = 5;
            }
        }
    } else if (request == 0x04 && value == 0x82) {
        if (index == 0x01) {
            expect_ahb = 1;
        } else if (length == 8 && data[3] == 0x10) {
            pending = (long)data[4] | (long)data[5] << 8 | (long)data[6] << 16 | (long)data[7] << 24;
        }
    }
    return length;
}

/* Linear reflectance of the simulated original at sensor column x, RGB row y. */
static double reflectance(int x, long y, int c)
{
    if (white_sheet) return 0.97;
    double v = 0.88;
    /* text-like bars */
    if ((y / 30) % 4 == 1 && (x / 40) % 3 != 2) v = 0.05;
    /* a red block */
    if (y > 1500 && y < 2000 && x > 600 && x < 1200) v = c == 0 ? 0.8 : 0.1;
    /* a gray ramp across the bottom */
    if (y > 2800 && y < 3200) v = 0.05 + 0.9 * x / (double)spl;
    return v;
}

static uint16_t sample(long line, int x)
{
    int c = (int)(line % 3);
    long y = line / 3;
    double dark = 4000 + (x % 2 ? 700 : 0) + (x * 7 % 420);
    double gain = 1.0 + 0.08 * sin(x / 37.0) + (c == 2 ? -0.05 : 0);
    double noise = ((x * 1103515245u + (unsigned)line * 12345u) >> 16 & 0xff) / 255.0 * 120 - 60;
    double v = dark + noise;
    if (lamp_on_at_start) v += 42000.0 * gain * reflectance(x, y, c);
    if (v < 0) v = 0;
    if (v > 65535) v = 65535;
    return (uint16_t)v;
}

int scanjet_usb_bulk_in(uint8_t endpoint, uint8_t *data, int length, int *transferred, int timeout_ms)
{
    *transferred = 0;
    if (!g_open) return -1;
    if (!scanning || pending <= 0 || produced >= frame_bytes) return ERR_TIMEOUT;
    if (getenv("FAKE_SHORT") && produced >= frame_bytes / 2) return 0; /* empty read: stream ended */
    long n = length;
    if (n > pending) n = pending;
    if (n > frame_bytes - produced) n = frame_bytes - produced;
    int bpl = spl * 2;
    for (long i = 0; i < n; i += 2) {
        long pos = produced + i;
        long line = pos / bpl;
        int x = (int)(pos % bpl) / 2;
        uint16_t v = sample(line, x);
        data[i] = (uint8_t)(v >> 8);
        if (i + 1 < n) data[i + 1] = (uint8_t)v;
    }
    produced += n;
    pending -= n;
    *transferred = (int)n;
    return 0;
}

int scanjet_usb_bulk_out(uint8_t endpoint, const uint8_t *data, int length, int *transferred, int timeout_ms)
{
    if (!g_open) return -1;
    expect_ahb = 0;
    *transferred = length;
    return 0;
}

int scanjet_usb_interrupt_in(uint8_t endpoint, uint8_t *data, int length, int *transferred, int timeout_ms)
{
    *transferred = 0;
    return ERR_TIMEOUT;
}

int scanjet_usb_list_endpoints(ScanjetEndpointInfo *out, int max_count) { return 0; }
