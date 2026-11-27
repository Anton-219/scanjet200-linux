/* scanjet200 — command-line tool for the HP Scanjet 200 on Linux. */
#include "scanjet.h"
#include "scanjet_usb.h"

#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef SJ_VERSION
#define SJ_VERSION "0.1.0"
#endif

static void on_signal(int sig)
{
    (void)sig;
    if (sj_cancel_requested) _exit(130); /* second Ctrl-C: hard exit */
    sj_cancel_requested = 1;
}

static void usage(FILE *f)
{
    fputs("scanjet200 " SJ_VERSION " — HP Scanjet 200 (03f0:1c05) on Linux\n"
          "\n"
          "usage:\n"
          "  scanjet200 list                     find the scanner\n"
          "  scanjet200 status                   read chip / carriage registers\n"
          "  scanjet200 home                     return a stuck carriage home\n"
          "  scanjet200 calibrate [--dpi N]      white A4 sheet on the glass, lid closed\n"
          "  scanjet200 scan [options]           scan to PNG\n"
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
          "  --feed N               FEEDL override (park → page top)\n"
          "  --keep-raw             keep the 16-bit CIS dump next to the PNG\n"
          "\n"
          "global: -v (debug), -q (quiet), --trace (log USB transfers)\n"
          "env:    SCANJET_DATA_DIR (replay programs), SCANJET_STATE_DIR (calibration)\n",
          f);
}

static int cmd_list(void)
{
    if (scanjet_usb_init() != 0) {
        fprintf(stderr, "error: %s\n", scanjet_usb_last_error());
        return 1;
    }
    ScanjetDeviceInfo info;
    int rc = scanjet_usb_find(&info);
    if (rc == 0) {
        printf("scanner found\n  %s %s\n  USB %04x:%04x  bcdDevice=%04x\n  bus %u addr %u  serial %s\n",
               info.manufacturer, info.product, info.vendor_id, info.product_id, info.bcd_device,
               info.bus, info.address, info.serial[0] ? info.serial : "—");
        if (!info.product[0])
            printf("  (no product string — probably no permission to open the device)\n");
    } else {
        fprintf(stderr, "error: %s\n", scanjet_usb_last_error());
    }
    scanjet_usb_exit();
    return rc == 0 ? 0 : 1;
}

static int cmd_status(void)
{
    if (sj_dev_open() != 0) {
        fprintf(stderr, "error: %s\n", sj_error());
        return 1;
    }
    uint8_t speed = 0;
    if (sj_control_in(0x0c, 0x8e, 0, &speed, 1) == 1)
        printf("USB mode     %s (probe 0x%02x)\n", speed & 0x08 ? "1.1" : "2.0", speed);
    const struct { uint16_t reg; const char *name; } regs[] = {
        {0x00, "chip"}, {0x06, "0x06 (bit4 = warm)"}, {0x100, "0x100 scan"},
        {0x101, "0x101 motor"}, {0xa7, "gpio a7"}, {0xa9, "gpio a9"},
    };
    int ok = 1;
    for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
        uint8_t v;
        if (sj_read_reg(regs[i].reg, &v) == 0) {
            printf("%-20s 0x%02x\n", regs[i].name, v);
        } else {
            printf("%-20s error: %s\n", regs[i].name, sj_error());
            ok = 0;
        }
    }
    uint8_t m;
    if (sj_read_reg(0x101, &m) == 0)
        printf("carriage     %s, motor %s\n", m & 0x08 ? "home" : "NOT home", m & 0x01 ? "running" : "idle");
    sj_dev_close();
    return ok ? 0 : 1;
}

static int cmd_home(void)
{
    if (sj_dev_open() != 0) {
        fprintf(stderr, "error: %s\n", sj_error());
        return 1;
    }
    int rc = sj_ensure_home();
    uint8_t m = 0;
    int home = sj_read_reg(0x101, &m) == 0 && (m & 0x08);
    sj_dev_close();
    printf("carriage %s\n", home ? "home" : "NOT home");
    return rc == 0 && home ? 0 : 1;
}

static int cmd_selftest(void)
{
    printf("data dir: %s\n", sj_data_dir());
    int ok = 1;
    for (int i = 0; i < 4; i++) {
        int ops = 0, start = 0;
        if (sj_program_check(&sj_modes[i], &ops, &start) == 0) {
            printf("  %-8s %5d ops, capture starts at op %d\n", sj_modes[i].resource, ops, start);
        } else {
            printf("  %-8s error: %s\n", sj_modes[i].resource, sj_error());
            ok = 0;
        }
    }
    printf("calibration dir: %s\n", sj_state_dir());
    for (int i = 0; i < 4; i++) {
        char p[PATH_MAX];
        sj_shading_path(&sj_modes[i], p, sizeof(p));
        printf("  %4d dpi pass: %s\n", sj_modes[i].dpi, access(p, R_OK) == 0 ? "calibrated" : "not calibrated");
    }
    return ok ? 0 : 1;
}

static int cmd_calibrate(int argc, char **argv)
{
    int dpi = 300;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--dpi") == 0 && i + 1 < argc) dpi = atoi(argv[++i]);
        else {
            fprintf(stderr, "calibrate: unknown option %s\n", argv[i]);
            return 2;
        }
    }
    const sj_mode *mode;
    int scale;
    if (sj_choose_mode(dpi, &mode, &scale) != 0) {
        fprintf(stderr, "error: %s\n", sj_error());
        return 2;
    }
    printf("calibrating the %d dpi pass\n"
           "  a clean, flat white A4 sheet over the whole glass, lid closed, do not move it\n",
           mode->dpi);
    if (sj_dev_open() != 0) {
        fprintf(stderr, "error: %s\n", sj_error());
        return 1;
    }
    const char *tmp = getenv("TMPDIR");
    sj_shading s;
    int rc = sj_calibrate(dpi, tmp && *tmp ? tmp : "/tmp", &s);
    sj_dev_close();
    if (rc != 0) {
        fprintf(stderr, "error: %s\n", sj_error());
        return 1;
    }
    char path[PATH_MAX];
    sj_shading_path(mode, path, sizeof(path));
    if (sj_shading_save(&s, path) != 0) {
        fprintf(stderr, "error: %s\n", sj_error());
        sj_shading_free(&s);
        return 1;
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
    printf("  column spread %.0f%%, white target %u\n", 100.0 * (hi - lo) / s.target, s.target);
    if (s.dark[1]) printf("  black level %u, column spread %d\n", s.dark_level, dhi - dlo);
    printf("  saved: %s\n", path);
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
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
#define TAKE() (v ? (i++, v) : (fprintf(stderr, "scan: %s needs a value\n", a), exit(2), ""))
        if (!strcmp(a, "-o") || !strcmp(a, "--output")) out = TAKE();
        else if (!strcmp(a, "--dpi")) o.dpi = atoi(TAKE());
        else if (!strcmp(a, "--mode")) {
            const char *m = TAKE();
            if (!strcmp(m, "color") || !strcmp(m, "colour")) o.kind = SJ_COLOR;
            else if (!strcmp(m, "gray") || !strcmp(m, "grey")) o.kind = SJ_GRAY;
            else if (!strcmp(m, "text")) o.kind = SJ_TEXT;
            else {
                fprintf(stderr, "scan: --mode color|gray|text\n");
                return 2;
            }
        } else if (!strcmp(a, "--size")) {
            const char *s = TAKE();
            if (!strcmp(s, "a4")) paper_w = 210, paper_h = 297;
            else if (!strcmp(s, "letter")) paper_w = 215.9, paper_h = 279.4;
            else {
                fprintf(stderr, "scan: --size a4|letter\n");
                return 2;
            }
        } else if (!strcmp(a, "--height")) height = atof(TAKE());
        else if (!strcmp(a, "--no-shading")) use_shading = 0;
        else if (!strcmp(a, "--gamma")) o.gamma = atof(TAKE());
        else if (!strcmp(a, "--feed")) o.feed_lines = (uint32_t)atol(TAKE());
        else if (!strcmp(a, "--keep-raw")) keep_raw = 1;
        else {
            fprintf(stderr, "scan: unknown option %s\n", a);
            return 2;
        }
#undef TAKE
    }
    o.crop_w_mm = paper_w;
    o.crop_x_mm = (SJ_BED_WIDTH_MM - paper_w) / 2;
    if (o.crop_x_mm < 0) o.crop_x_mm = 0;
    o.height_mm = height > 0 ? (height < paper_h ? height : paper_h) : paper_h;

    const sj_mode *mode;
    int scale;
    if (sj_choose_mode(o.dpi, &mode, &scale) != 0) {
        fprintf(stderr, "error: %s\n", sj_error());
        return 2;
    }
    size_t ol = strlen(out);
    if (ol < 4 || strcasecmp(out + ol - 4, ".png") != 0) {
        fprintf(stderr, "scan: output must be a .png file\n");
        return 2;
    }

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

    sj_log("scanning → %s (%d dpi, %s)", out, o.dpi,
           o.kind == SJ_COLOR ? "color" : o.kind == SJ_GRAY ? "gray" : "text");
    if (sj_dev_open() != 0) {
        fprintf(stderr, "error: %s\n", sj_error());
        if (have_shading) sj_shading_free(&shading);
        return 1;
    }
    sj_scan_result r;
    int rc = sj_scan(&o, &r);
    sj_dev_close();
    if (!keep_raw) unlink(raw);
    if (have_shading) sj_shading_free(&shading);
    if (rc != 0) {
        fprintf(stderr, "error: %s\n", sj_error());
        return sj_cancel_requested ? 130 : 1;
    }
    printf("%s\n", out);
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
        else argv[++n] = argv[i];
    }
    argc = n + 1;
    if (argc < 2) {
        usage(stderr);
        return 2;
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
    fprintf(stderr, "unknown command: %s\n\n", cmd);
    usage(stderr);
    return 2;
}
