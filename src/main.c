/* scanjet200 — command-line tool for the HP Scanjet 200 on Linux.
 * The interface (commands, --json events, exit codes) is described in docs/interface.md. */
#include "scanjet.h"
#include "scanjet_usb.h"

#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#ifndef SJ_VERSION
#define SJ_VERSION "0.2.0"
#endif

static void on_signal(int sig)
{
    (void)sig;
    if (sj_cancel_requested) _exit(SJ_E_CANCELLED); /* second Ctrl-C: hard exit */
    sj_cancel_requested = 1;
}

static void usage(FILE *f)
{
    fputs("scanjet200 " SJ_VERSION " — HP Scanjet 200 (03f0:1c05) on Linux\n"
          "\n"
          "usage:\n"
          "  scanjet200 list                     find the scanner\n"
          "  scanjet200 status                   read chip / carriage registers, calibration\n"
          "  scanjet200 home                     return a stuck carriage home\n"
          "  scanjet200 calibrate [--dpi N]      white A4 sheet on the glass, lid closed\n"
          "  scanjet200 scan [options]           scan one page to PNG\n"
          "  scanjet200 selftest                 parse replay programs (no scanner needed)\n"
          "\n"
          "scan options:\n"
          "  -o, --output FILE      PNG path (default scan.png)\n"
          "  --dpi N                75 100 150 200 300 600 1200 2400 (default 300)\n"
          "  --mode M               color | gray | text (default color)\n"
          "  --size S               a4 | letter (default a4)\n"
          "  --height MM            only the top MM millimetres\n"
          "  --no-shading           ignore calibration\n"
          "  --gamma G              tone curve instead of sRGB\n"
          "  --feed N               FEEDL override (park → page top; diagnostics only)\n"
          "  --keep-raw             keep the 16-bit CIS dump next to the PNG\n"
          "\n"
          "global: --json (JSON lines on stdout), -v (debug), -q (quiet), --trace (log USB)\n"
          "env:    SCANJET_DATA_DIR (replay programs), SCANJET_STATE_DIR (calibration)\n"
          "exit:   0 ok, 1 failed, 2 usage, 3 not found, 4 busy, 5 permission,\n"
          "        6 device error, 130 cancelled\n",
          f);
}

/* ---------- output helpers ---------- */

/* Human-readable report lines: stdout normally, stderr in --json mode. */
static FILE *human(void) { return sj_json ? stderr : stdout; }

static void json_begin(const char *event, const char *command)
{
    fputs("{\"event\":", stdout);
    sj_json_str(stdout, event);
    if (command) {
        fputs(",\"command\":", stdout);
        sj_json_str(stdout, command);
    }
}

static void json_kv_str(const char *key, const char *value)
{
    printf(",\"%s\":", key);
    sj_json_str(stdout, value);
}

static void json_kv_int(const char *key, long value) { printf(",\"%s\":%ld", key, value); }
static void json_kv_bool(const char *key, int value) { printf(",\"%s\":%s", key, value ? "true" : "false"); }

static void json_end(void)
{
    fputs("}\n", stdout);
    fflush(stdout);
}

/* Report the current error (sj_error / sj_error_code) and return its exit code. */
static int fail(const char *command)
{
    sj_errcode code = sj_error_code();
    if (sj_cancel_requested) code = SJ_E_CANCELLED;
    if (code == SJ_OK) code = SJ_E_FAILED;
    if (sj_json) {
        json_begin("error", command);
        json_kv_str("code", sj_error_name(code));
        json_kv_int("exit", code);
        json_kv_str("message", sj_error());
        json_end();
    } else {
        fprintf(stderr, "error: %s\n", sj_error());
    }
    return code;
}

static int usage_error(const char *command, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static int usage_error(const char *command, const char *fmt, ...)
{
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    sj_fail(SJ_E_USAGE, "%s", msg);
    return fail(command);
}

static void json_calibration_map(void)
{
    fputs(",\"calibrated\":{", stdout);
    for (int i = 0; i < 4; i++) {
        char p[PATH_MAX];
        sj_shading_path(&sj_modes[i], p, sizeof(p));
        printf("%s\"%d\":%s", i ? "," : "", sj_modes[i].dpi, access(p, R_OK) == 0 ? "true" : "false");
    }
    fputc('}', stdout);
}

/* ---------- commands ---------- */

static int cmd_list(void)
{
    if (scanjet_usb_init() != 0) {
        sj_set_error("%s", scanjet_usb_last_error());
        return fail("list");
    }
    ScanjetDeviceInfo info;
    int rc = scanjet_usb_find(&info);
    if (rc != 0) {
        sj_fail(scanjet_usb_last_kind() == SCANJET_USB_ERR_ACCESS ? SJ_E_PERMISSION : SJ_E_NOT_FOUND,
                "%s", scanjet_usb_last_error());
        scanjet_usb_exit();
        return fail("list");
    }
    scanjet_usb_exit();
    int accessible = info.product[0] != 0;
    if (sj_json) {
        char id[8];
        json_begin("device", "list");
        snprintf(id, sizeof(id), "%04x", info.vendor_id);
        json_kv_str("vendor_id", id);
        snprintf(id, sizeof(id), "%04x", info.product_id);
        json_kv_str("product_id", id);
        json_kv_int("bus", info.bus);
        json_kv_int("address", info.address);
        json_kv_str("manufacturer", info.manufacturer);
        json_kv_str("product", info.product);
        json_kv_str("serial", info.serial);
        json_kv_bool("accessible", accessible);
        json_end();
    } else {
        printf("scanner found\n  %s %s\n  USB %04x:%04x  bcdDevice=%04x\n  bus %u addr %u  serial %s\n",
               info.manufacturer, info.product, info.vendor_id, info.product_id, info.bcd_device,
               info.bus, info.address, info.serial[0] ? info.serial : "—");
        if (!accessible) printf("  (no product string — probably no permission to open the device)\n");
    }
    return 0;
}

static int cmd_status(void)
{
    if (sj_dev_open() != 0) return fail("status");
    uint8_t speed = 0;
    int have_speed = sj_control_in(0x0c, 0x8e, 0, &speed, 1) == 1;
    const struct { uint16_t reg; const char *name, *key; } regs[] = {
        {0x00, "chip", "chip"}, {0x06, "0x06 (bit4 = warm)", "reg_06"}, {0x100, "0x100 scan", "reg_100"},
        {0x101, "0x101 motor", "reg_101"}, {0xa7, "gpio a7", "gpio_a7"}, {0xa9, "gpio a9", "gpio_a9"},
    };
    enum { NREGS = sizeof(regs) / sizeof(regs[0]) };
    uint8_t val[NREGS];
    int ok[NREGS];
    char err[NREGS][128];
    int all_ok = 1;
    for (int i = 0; i < NREGS; i++) {
        ok[i] = sj_read_reg(regs[i].reg, &val[i]) == 0;
        if (!ok[i]) {
            snprintf(err[i], sizeof(err[i]), "%s", sj_error());
            all_ok = 0;
        }
    }
    uint8_t m = 0;
    int have_motor = sj_read_reg(0x101, &m) == 0;
    sj_dev_close();

    if (sj_json) {
        json_begin("status", "status");
        if (have_speed) json_kv_str("usb", speed & 0x08 ? "1.1" : "2.0");
        fputs(",\"registers\":{", stdout);
        int first = 1;
        for (int i = 0; i < NREGS; i++) {
            if (!ok[i]) continue;
            printf("%s\"%s\":%u", first ? "" : ",", regs[i].key, val[i]);
            first = 0;
        }
        fputc('}', stdout);
        if (have_motor) {
            json_kv_bool("carriage_home", m & 0x08);
            json_kv_bool("motor_running", m & 0x01);
        }
        json_calibration_map();
        json_kv_bool("registers_ok", all_ok);
        json_end();
    } else {
        if (have_speed) printf("USB mode     %s (probe 0x%02x)\n", speed & 0x08 ? "1.1" : "2.0", speed);
        for (int i = 0; i < NREGS; i++) {
            if (ok[i]) printf("%-20s 0x%02x\n", regs[i].name, val[i]);
            else printf("%-20s error: %s\n", regs[i].name, err[i]);
        }
        if (have_motor)
            printf("carriage     %s, motor %s\n", m & 0x08 ? "home" : "NOT home", m & 0x01 ? "running" : "idle");
        for (int i = 0; i < 4; i++) {
            char p[PATH_MAX];
            sj_shading_path(&sj_modes[i], p, sizeof(p));
            printf("calibration  %4d dpi pass: %s\n", sj_modes[i].dpi,
                   access(p, R_OK) == 0 ? "yes" : "no");
        }
    }
    if (!all_ok) {
        sj_fail(SJ_E_DEVICE, "some registers could not be read");
        if (!sj_json) fprintf(stderr, "error: %s\n", sj_error());
        return SJ_E_DEVICE;
    }
    return 0;
}

static int cmd_home(void)
{
    if (sj_dev_open() != 0) return fail("home");
    int rc = sj_ensure_home();
    uint8_t m = 0;
    int home = sj_read_reg(0x101, &m) == 0 && (m & 0x08);
    sj_dev_close();
    if (rc != 0) {
        if (sj_cancel_requested) sj_fail(SJ_E_CANCELLED, "cancelled");
        return fail("home");
    }
    if (!home) {
        sj_fail(SJ_E_DEVICE, "carriage did not return home");
        return fail("home");
    }
    if (sj_json) {
        json_begin("done", "home");
        json_kv_bool("carriage_home", 1);
        json_end();
    } else {
        printf("carriage home\n");
    }
    return 0;
}

static int cmd_selftest(void)
{
    int ok = 1;
    if (sj_json) {
        json_begin("selftest", "selftest");
        json_kv_str("data_dir", sj_data_dir());
        json_kv_str("state_dir", sj_state_dir());
        fputs(",\"programs\":{", stdout);
    } else {
        printf("data dir: %s\n", sj_data_dir());
    }
    for (int i = 0; i < 4; i++) {
        int ops = 0, start = 0;
        int good = sj_program_check(&sj_modes[i], &ops, &start) == 0;
        ok &= good;
        if (sj_json) {
            printf("%s\"%s\":", i ? "," : "", sj_modes[i].resource);
            if (good) printf("{\"ok\":true,\"ops\":%d,\"start_op\":%d}", ops, start);
            else {
                fputs("{\"ok\":false,\"message\":", stdout);
                sj_json_str(stdout, sj_error());
                fputc('}', stdout);
            }
        } else if (good) {
            printf("  %-8s %5d ops, capture starts at op %d\n", sj_modes[i].resource, ops, start);
        } else {
            printf("  %-8s error: %s\n", sj_modes[i].resource, sj_error());
        }
    }
    if (sj_json) {
        fputc('}', stdout);
        json_calibration_map();
        json_kv_bool("ok", ok);
        json_end();
    } else {
        printf("calibration dir: %s\n", sj_state_dir());
        for (int i = 0; i < 4; i++) {
            char p[PATH_MAX];
            sj_shading_path(&sj_modes[i], p, sizeof(p));
            printf("  %4d dpi pass: %s\n", sj_modes[i].dpi, access(p, R_OK) == 0 ? "calibrated" : "not calibrated");
        }
    }
    return ok ? 0 : SJ_E_FAILED;
}

static int cmd_calibrate(int argc, char **argv)
{
    int dpi = 300;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--dpi") == 0 && i + 1 < argc) dpi = atoi(argv[++i]);
        else return usage_error("calibrate", "calibrate: unknown option %s", argv[i]);
    }
    const sj_mode *mode;
    int scale;
    if (sj_choose_mode(dpi, &mode, &scale) != 0) return fail("calibrate");
    fprintf(human(), "calibrating the %d dpi pass\n"
            "  a clean, flat white A4 sheet over the whole glass, lid closed, do not move it\n",
            mode->dpi);
    if (sj_dev_open() != 0) return fail("calibrate");
    const char *tmp = getenv("TMPDIR");
    sj_shading s;
    int rc = sj_calibrate(dpi, tmp && *tmp ? tmp : "/tmp", &s);
    sj_progress_step = NULL;
    sj_dev_close();
    if (rc != 0) return fail("calibrate");
    char path[PATH_MAX];
    sj_shading_path(mode, path, sizeof(path));
    if (sj_shading_save(&s, path) != 0) {
        sj_shading_free(&s);
        return fail("calibrate");
    }
    uint16_t lo = 65535, hi = 0, dlo = 65535, dhi = 0;
    for (int x = 0; x < s.width; x++) {
        if (s.white[1][x] < lo) lo = s.white[1][x];
        if (s.white[1][x] > hi) hi = s.white[1][x];
        if (s.dark[1]) {
            if (s.dark[1][x] < dlo) dlo = s.dark[1][x];
            if (s.dark[1][x] > dhi) dhi = s.dark[1][x];
        }
    }
    double spread = 100.0 * (hi - lo) / s.target;
    fprintf(human(), "  column spread %.0f%%, white target %u\n", spread, s.target);
    if (s.dark[1]) fprintf(human(), "  black level %u, column spread %d\n", s.dark_level, dhi - dlo);
    fprintf(human(), "  saved: %s\n", path);
    if (sj_json) {
        json_begin("done", "calibrate");
        json_kv_int("pass_dpi", mode->dpi);
        json_kv_str("profile", path);
        json_kv_int("white_target", s.target);
        json_kv_int("column_spread_pct", (long)(spread + 0.5));
        if (s.dark[1]) json_kv_int("black_level", s.dark_level);
        json_end();
    }
    sj_shading_free(&s);
    return 0;
}

static int cmd_scan(int argc, char **argv)
{
    sj_scan_options o;
    sj_scan_options_default(&o);
    const char *out = "scan.png";
    int use_shading = 1, keep_raw = 0;
    double paper_w = 210, paper_h = 297, height = -1;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        int takes = !strcmp(a, "-o") || !strcmp(a, "--output") || !strcmp(a, "--dpi") ||
                    !strcmp(a, "--mode") || !strcmp(a, "--size") || !strcmp(a, "--height") ||
                    !strcmp(a, "--gamma") || !strcmp(a, "--feed");
        const char *v = NULL;
        if (takes) {
            if (i + 1 >= argc) return usage_error("scan", "scan: %s needs a value", a);
            v = argv[++i];
        }
        if (!strcmp(a, "-o") || !strcmp(a, "--output")) out = v;
        else if (!strcmp(a, "--dpi")) o.dpi = atoi(v);
        else if (!strcmp(a, "--mode")) {
            if (!strcmp(v, "color") || !strcmp(v, "colour")) o.kind = SJ_COLOR;
            else if (!strcmp(v, "gray") || !strcmp(v, "grey")) o.kind = SJ_GRAY;
            else if (!strcmp(v, "text")) o.kind = SJ_TEXT;
            else return usage_error("scan", "scan: --mode color|gray|text");
        } else if (!strcmp(a, "--size")) {
            if (!strcmp(v, "a4")) paper_w = 210, paper_h = 297;
            else if (!strcmp(v, "letter")) paper_w = 215.9, paper_h = 279.4;
            else return usage_error("scan", "scan: --size a4|letter");
        } else if (!strcmp(a, "--height")) height = atof(v);
        else if (!strcmp(a, "--gamma")) o.gamma = atof(v);
        else if (!strcmp(a, "--feed")) o.feed_lines = (uint32_t)atol(v);
        else if (!strcmp(a, "--no-shading")) use_shading = 0;
        else if (!strcmp(a, "--keep-raw")) keep_raw = 1;
        else return usage_error("scan", "scan: unknown option %s", a);
    }
    o.crop_w_mm = paper_w;
    o.crop_x_mm = (SJ_BED_WIDTH_MM - paper_w) / 2;
    if (o.crop_x_mm < 0) o.crop_x_mm = 0;
    o.height_mm = height > 0 ? (height < paper_h ? height : paper_h) : paper_h;

    const sj_mode *mode;
    int scale;
    if (sj_choose_mode(o.dpi, &mode, &scale) != 0) return fail("scan");
    size_t ol = strlen(out);
    if (ol < 4 || strcasecmp(out + ol - 4, ".png") != 0)
        return usage_error("scan", "scan: output must be a .png file");

    sj_shading shading;
    int have_shading = 0;
    if (use_shading) {
        char p[PATH_MAX];
        sj_shading_path(mode, p, sizeof(p));
        if (sj_shading_load(&shading, p) == 0) {
            have_shading = 1;
            o.shading = &shading;
            sj_log("  calibration: %s%s", p, shading.dark[0] ? "" : " (white only — rerun calibrate)");
        } else {
            sj_log("  no calibration for the %d dpi pass — expect vertical bands, run `scanjet200 calibrate --dpi %d`",
                   mode->dpi, o.dpi);
        }
    }

    char raw[PATH_MAX + 8];
    snprintf(raw, sizeof(raw), "%.*s.raw16", (int)(ol - 4), out);
    o.raw_path = raw;
    o.out_path = out;
    const char *mode_name = o.kind == SJ_COLOR ? "color" : o.kind == SJ_GRAY ? "gray" : "text";

    sj_log("scanning → %s (%d dpi, %s)", out, o.dpi, mode_name);
    if (sj_dev_open() != 0) {
        if (have_shading) sj_shading_free(&shading);
        return fail("scan");
    }
    sj_scan_result r;
    int rc = sj_scan(&o, &r);
    sj_dev_close();
    if (!keep_raw) unlink(raw);
    if (have_shading) sj_shading_free(&shading);
    if (rc != 0) return fail("scan");
    if (!r.complete) sj_log("warning: the data stream ended early — the image is shorter than requested");
    if (sj_json) {
        json_begin("done", "scan");
        json_kv_str("path", out);
        json_kv_int("width", r.width);
        json_kv_int("height", r.height);
        json_kv_int("dpi", o.dpi);
        json_kv_str("mode", mode_name);
        json_kv_bool("calibrated", have_shading);
        json_kv_bool("complete", r.complete);
        json_end();
    } else {
        printf("%s\n", out);
    }
    sj_log("done: %d×%d", r.width, r.height);
    return 0;
}

int main(int argc, char **argv)
{
    struct sigaction sa = {0};
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /* global flags anywhere on the line */
    int n = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) sj_verbose = 2;
        else if (!strcmp(argv[i], "-q")) sj_verbose = 0;
        else if (!strcmp(argv[i], "--trace")) sj_trace = 1;
        else if (!strcmp(argv[i], "--json")) sj_json = 1;
        else argv[++n] = argv[i];
    }
    argc = n + 1;
    if (argc < 2) {
        usage(stderr);
        return SJ_E_USAGE;
    }
    const char *cmd = argv[1];
    if (!strcmp(cmd, "list")) return cmd_list();
    if (!strcmp(cmd, "status")) return cmd_status();
    if (!strcmp(cmd, "home")) return cmd_home();
    if (!strcmp(cmd, "selftest")) return cmd_selftest();
    if (!strcmp(cmd, "calibrate")) return cmd_calibrate(argc - 2, argv + 2);
    if (!strcmp(cmd, "scan")) return cmd_scan(argc - 2, argv + 2);
    if (!strcmp(cmd, "--version")) {
        puts("scanjet200 " SJ_VERSION);
        return 0;
    }
    if (!strcmp(cmd, "-h") || !strcmp(cmd, "--help") || !strcmp(cmd, "help")) {
        usage(stdout);
        return 0;
    }
    if (sj_json) return usage_error(NULL, "unknown command: %s", cmd);
    fprintf(stderr, "unknown command: %s\n\n", cmd);
    usage(stderr);
    return SJ_E_USAGE;
}
