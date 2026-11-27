/* Genesys GL848+ USB access: registers, AHB writes, bulk transfers. */
#include "scanjet.h"
#include "scanjet_usb.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define REQ_REGISTER 0x0c
#define REQ_BUFFER 0x04
#define VAL_BUFFER 0x82
#define VAL_SET_REGISTER 0x83
#define VAL_GET_REGISTER 0x8e
#define USB_TIMEOUT_MS 5000
#define EP_BULK_IN 0x81
#define EP_BULK_OUT 0x02

int sj_verbose = 1;
int sj_trace = 0;
volatile sig_atomic_t sj_cancel_requested = 0;

static char g_err[512];
static sj_errcode g_code = SJ_OK;

void sj_set_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof(g_err), fmt, ap);
    va_end(ap);
    g_code = SJ_E_FAILED;
}

void sj_fail(sj_errcode code, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof(g_err), fmt, ap);
    va_end(ap);
    g_code = code;
}

void sj_wrap_error(const char *fmt, ...)
{
    char prefix[256], old[sizeof(g_err)];
    snprintf(old, sizeof(old), "%s", g_err);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(prefix, sizeof(prefix), fmt, ap);
    va_end(ap);
    char joined[sizeof(prefix) + sizeof(old) + 2];
    snprintf(joined, sizeof(joined), "%s: %s", prefix, old);
    size_t n = strlen(joined);
    if (n >= sizeof(g_err)) n = sizeof(g_err) - 1; /* truncate */
    memcpy(g_err, joined, n);
    g_err[n] = 0;
}

const char *sj_error(void) { return g_err; }
sj_errcode sj_error_code(void) { return g_code; }

const char *sj_error_name(sj_errcode code)
{
    switch (code) {
    case SJ_OK: return "ok";
    case SJ_E_USAGE: return "usage";
    case SJ_E_NOT_FOUND: return "not_found";
    case SJ_E_BUSY: return "busy";
    case SJ_E_PERMISSION: return "permission";
    case SJ_E_DEVICE: return "device";
    case SJ_E_CANCELLED: return "cancelled";
    default: return "failed";
    }
}

/* ---------- JSON lines ---------- */

int sj_json = 0;
const char *sj_progress_step = NULL;

void sj_json_str(FILE *f, const char *s)
{
    fputc('"', f);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (*p == '"' || *p == '\\') fprintf(f, "\\%c", *p);
        else if (*p == '\n') fputs("\\n", f);
        else if (*p < 0x20) fprintf(f, "\\u%04x", *p);
        else fputc(*p, f);
    }
    fputc('"', f);
}

void sj_progress(const char *phase, double percent, double eta_s)
{
    static const char *last_phase = NULL;
    static const char *last_step = NULL;
    static int last_pct = -2;
    if (!sj_json) return;
    int pct = percent < 0 ? -1 : (int)(percent > 100 ? 100 : percent);
    if (phase == last_phase && sj_progress_step == last_step && pct == last_pct) return;
    last_phase = phase;
    last_step = sj_progress_step;
    last_pct = pct;
    fputs("{\"event\":\"progress\"", stdout);
    if (sj_progress_step) {
        fputs(",\"step\":", stdout);
        sj_json_str(stdout, sj_progress_step);
    }
    fputs(",\"phase\":", stdout);
    sj_json_str(stdout, phase);
    if (pct >= 0) printf(",\"percent\":%d", pct);
    if (eta_s >= 0) printf(",\"eta_s\":%.0f", eta_s);
    fputs("}\n", stdout);
    fflush(stdout);
}

void sj_log(const char *fmt, ...)
{
    if (sj_verbose < 1) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

void sj_debug(const char *fmt, ...)
{
    if (sj_verbose < 2) return;
    va_list ap;
    va_start(ap, fmt);
    fputs("  [debug] ", stderr);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void trace_bytes(const char *dir, uint8_t req, uint16_t value, uint16_t index,
                        const uint8_t *data, int len)
{
    if (!sj_trace) return;
    fprintf(stderr, "usb %s req=%02x val=%04x idx=%04x len=%d", dir, req, value, index, len);
    int n = len < 16 ? len : 16;
    if (data && n > 0) {
        fputs(" :", stderr);
        for (int i = 0; i < n; i++) fprintf(stderr, " %02x", data[i]);
        if (len > n) fputs(" …", stderr);
    }
    fputc('\n', stderr);
}

/* ---------- modes (from the Windows logs) ---------- */

const sj_mode sj_modes[4] = {
    {300, "hp_300", 2580, 10524, 543, 196080, 13},
    {600, "hp_600", 5160, 21048, 489, 1042320, 47},
    {1200, "hp_1200", 10320, 42096, 552, 1032000, 180},
    {2400, "hp_2400", 20640, 84168, 552, 1032000, 707},
};

static const int k_user_dpi[] = {75, 100, 150, 200, 300, 600, 1200, 2400};

int sj_choose_mode(int output_dpi, const sj_mode **mode, int *scale)
{
    int allowed = 0;
    for (size_t i = 0; i < sizeof(k_user_dpi) / sizeof(k_user_dpi[0]); i++)
        if (k_user_dpi[i] == output_dpi) allowed = 1;
    if (!allowed) {
        sj_fail(SJ_E_USAGE, "dpi %d is not supported, available: 75, 100, 150, 200, 300, 600, 1200, 2400",
                     output_dpi);
        return -1;
    }
    for (int i = 0; i < 4; i++) {
        if (sj_modes[i].dpi % output_dpi == 0 && sj_modes[i].dpi / output_dpi <= 8) {
            *mode = &sj_modes[i];
            *scale = sj_modes[i].dpi / output_dpi;
            return 0;
        }
    }
    sj_set_error("dpi %d is not supported", output_dpi);
    return -1;
}

/* ---------- raw transfers ---------- */

int sj_control_in(uint8_t request, uint16_t value, uint16_t index, uint8_t *data, uint16_t length)
{
    int rc = scanjet_usb_control_in(request, value, index, data, length, USB_TIMEOUT_MS);
    if (rc < 0) {
        sj_fail(SJ_E_DEVICE, "%s", scanjet_usb_last_error());
        return -1;
    }
    trace_bytes("IN ", request, value, index, data, rc);
    return rc;
}

int sj_control_out(uint8_t request, uint16_t value, uint16_t index, const uint8_t *data, uint16_t length)
{
    trace_bytes("OUT", request, value, index, data, length);
    int rc = scanjet_usb_control_out(request, value, index, data, length, USB_TIMEOUT_MS);
    if (rc < 0) {
        sj_fail(SJ_E_DEVICE, "%s", scanjet_usb_last_error());
        return -1;
    }
    return 0;
}

int sj_bulk_write(const uint8_t *data, int length)
{
    int n = 0;
    if (sj_trace) fprintf(stderr, "usb BULK OUT len=%d\n", length);
    int rc = scanjet_usb_bulk_out(EP_BULK_OUT, data, length, &n, 4000);
    if (rc != 0) {
        sj_fail(SJ_E_DEVICE, "%s", scanjet_usb_last_error());
        return -1;
    }
    return 0;
}

int sj_bulk_read(uint8_t *data, int length, int timeout_ms, int *got, int *timed_out)
{
    int n = 0;
    int rc = scanjet_usb_bulk_in(EP_BULK_IN, data, length, &n, timeout_ms);
    *got = n;
    *timed_out = rc != 0 && scanjet_usb_is_timeout(rc);
    if (sj_trace) fprintf(stderr, "usb BULK IN want=%d got=%d%s\n", length, n, *timed_out ? " (timeout)" : "");
    if (rc != 0 && !*timed_out) {
        sj_fail(SJ_E_DEVICE, "%s", scanjet_usb_last_error());
        return -1;
    }
    return 0;
}

/* GL847/GL848 register read: vendor IN 0x04, value 0x8e (|0x100 for the high bank),
 * index 0x22 + (addr << 8) truncated to 16 bit, reply [value, 0x55]. */
int sj_read_reg(uint16_t address, uint8_t *value)
{
    uint16_t usb_value = VAL_GET_REGISTER | (address > 0xff ? 0x100 : 0);
    uint16_t index = (uint16_t)(0x22 + (uint16_t)(address << 8));
    uint8_t buf[2] = {0, 0};
    int rc = sj_control_in(REQ_BUFFER, usb_value, index, buf, 2);
    if (rc < 0) return -1;
    if (rc != 2) {
        sj_fail(SJ_E_DEVICE, "short reply reading register 0x%02x", address);
        return -1;
    }
    if (buf[1] != 0x55) {
        sj_fail(SJ_E_DEVICE, "register 0x%02x: USB status 0x%02x, expected 0x55", address, buf[1]);
        return -1;
    }
    *value = buf[0];
    return 0;
}

int sj_write_reg(uint16_t address, uint8_t value)
{
    uint16_t usb_value = VAL_SET_REGISTER | (address > 0xff ? 0x100 : 0);
    uint8_t buf[2] = {(uint8_t)(address & 0xff), value};
    return sj_control_out(REQ_BUFFER, usb_value, 0, buf, 2);
}

int sj_begin_bulk_read(uint32_t size)
{
    uint8_t header[8] = {0x00, 0x00, 0x00, 0x10,
                         (uint8_t)(size & 0xff), (uint8_t)((size >> 8) & 0xff),
                         (uint8_t)((size >> 16) & 0xff), (uint8_t)((size >> 24) & 0xff)};
    return sj_control_out(REQ_BUFFER, VAL_BUFFER, 0, header, sizeof(header));
}

/* ---------- session ---------- */

int sj_dev_open(void)
{
    if (scanjet_usb_init() != 0) {
        sj_set_error("%s", scanjet_usb_last_error());
        return -1;
    }
    if (scanjet_usb_open() != 0) {
        switch (scanjet_usb_last_kind()) {
        case SCANJET_USB_ERR_NOT_FOUND:
            sj_fail(SJ_E_NOT_FOUND, "%s — is the scanner connected?", scanjet_usb_last_error());
            break;
        case SCANJET_USB_ERR_ACCESS:
            sj_fail(SJ_E_PERMISSION, "%s — see README, Permissions", scanjet_usb_last_error());
            break;
        case SCANJET_USB_ERR_BUSY:
            sj_fail(SJ_E_BUSY, "%s", scanjet_usb_last_error());
            break;
        default:
            sj_fail(SJ_E_DEVICE, "%s", scanjet_usb_last_error());
        }
        scanjet_usb_exit();
        return -1;
    }
    return 0;
}

void sj_dev_close(void)
{
    if (!scanjet_usb_is_open()) {
        scanjet_usb_exit();
        return;
    }
    uint8_t status = 0;
    if (sj_read_reg(0x101, &status) == 0 && (status & 0x01)) {
        sj_log("waiting for carriage home...");
        sj_wait_for_home(60);
    }
    uint8_t capture = 0;
    if (sj_read_reg(0x100, &capture) == 0 && capture == 0x33) {
        sj_write_reg(0x0f, 0x00);
        uint8_t r01 = 0;
        if (sj_read_reg(0x01, &r01) == 0) sj_write_reg(0x01, r01 & (uint8_t)~0x01);
    }
    scanjet_usb_exit();
}
