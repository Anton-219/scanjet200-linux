/* Capture sequence of the HP Scanjet 200 (GL848+), after kropochev/scanjet200 ScanEngine. */
#include "scanjet.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void sleep_s(double s)
{
    struct timespec ts = {(time_t)s, (long)((s - (time_t)s) * 1e9)};
    nanosleep(&ts, NULL);
}

void sj_scan_options_default(sj_scan_options *o)
{
    memset(o, 0, sizeof(*o));
    o->dpi = 300;
    o->kind = SJ_COLOR;
    /* A4, centred on the 218 mm bed */
    o->crop_x_mm = (SJ_BED_WIDTH_MM - 210.0) / 2;
    o->crop_w_mm = 210.0;
    o->height_mm = 297.0;
}

/* 0x101: bit 0x08 home sensor, bit 0x01 motor running. Wait for both. */
int sj_wait_for_home(double timeout_s)
{
    double deadline = now_s() + timeout_s;
    while (now_s() < deadline) {
        uint8_t status;
        if (sj_read_reg(0x101, &status) != 0) return 0;
        if ((status & 0x08) && !(status & 0x01)) return 1;
        sleep_s(0.02);
    }
    return 0;
}

/* Finish as HP does: drop SCAN, the carriage returns home. */
static void park_carriage(void)
{
    sj_progress("parking", -1, -1);
    for (int i = 0; i < 2; i++) {
        sj_write_reg(0x0a, 0x40);
        sj_write_reg(0x01, 0xc0);
    }
    if (!sj_wait_for_home(60))
        sj_log("warning: carriage did not return home — the next scan may be offset");
}

/* 0x100 (high bank): 0xb2 buffer empty, 0x36 ramp, 0x33 data flowing. */
static int wait_for_image_data(double timeout_s)
{
    double deadline = now_s() + timeout_s;
    uint8_t seen[16];
    int nseen = 0;
    do {
        if (sj_cancel_requested) return -2;
        uint8_t status = 0;
        if (sj_read_reg(0x100, &status) != 0) status = 0;
        if (nseen == 0 || (seen[nseen - 1] != status && nseen < 16)) seen[nseen++] = status;
        if ((status & 0x01) && !(status & 0x80)) {
            if (sj_verbose >= 2 && nseen > 1) {
                fprintf(stderr, "  [debug] 0x100:");
                for (int i = 0; i < nseen; i++) fprintf(stderr, " %02x", seen[i]);
                fputc('\n', stderr);
            }
            return 1;
        }
        sleep_s(0.005);
    } while (now_s() < deadline);
    fprintf(stderr, "  0x100 stuck at:");
    for (int i = 0; i < nseen; i++) fprintf(stderr, " %02x", seen[i]);
    fputc('\n', stderr);
    return 0;
}

/* Recovery if a previous run died with the carriage in the field: the chip has no
 * "go home" command, so a short dummy pass pulls it back. */
int sj_ensure_home(void)
{
    uint8_t status = 0;
    if (sj_read_reg(0x101, &status) != 0 || status == 0) return 0;
    if ((status & 0x08) && !(status & 0x01)) return 0;
    if (status & 0x01) {
        sj_progress("homing", -1, -1);
        sj_wait_for_home(60);
        return 0;
    }
    sj_log("  carriage not home (0x101=%02x) — dummy pass", status);
    sj_progress("homing", -1, -1);
    const sj_mode *quick = &sj_modes[0];
    (void)sj_program_run_init(quick, 120, quick->feed_lines, 0, 0);
    (void)wait_for_image_data(10);
    park_carriage();
    return sj_cancel_requested ? -1 : 0;
}

/* Bulk is synchronous; poll in 1 s slices so Ctrl-C is not stuck behind 30 s. */
static int read_chunk(uint8_t *buf, int size, int *got)
{
    double deadline = now_s() + 30;
    for (;;) {
        if (sj_cancel_requested) return -2;
        int timed_out = 0;
        if (sj_bulk_read(buf, size, 1000, got, &timed_out) != 0) return -1;
        if (*got > 0 || !timed_out) return 0;
        if (now_s() >= deadline) {
            sj_fail(SJ_E_DEVICE, "bulk read timed out");
            return -1;
        }
    }
}

int sj_scan(const sj_scan_options *o, sj_scan_result *r)
{
    memset(r, 0, sizeof(*r));
    const sj_mode *mode;
    int scale;
    if (sj_choose_mode(o->dpi, &mode, &scale) != 0) return -1;
    int color = o->kind == SJ_COLOR;
    int page_rows = sj_mode_page_rows(mode);
    int bpl = sj_mode_bytes_per_line(mode);

    /* LINCNT counts single-colour lines (×3); rows are a multiple of scale.
     * Y is cropped in software: capture from the top, drop rows above crop_y. */
    int skip_raw = (int)lround(page_rows * o->crop_y_mm / SJ_BED_HEIGHT_MM);
    if (skip_raw < 0) skip_raw = 0;
    skip_raw = skip_raw / scale * scale;
    int wanted = (int)lround(page_rows * o->height_mm / SJ_BED_HEIGHT_MM);
    int avail = page_rows - skip_raw;
    int rows = (wanted < avail ? wanted : avail) / scale * scale;
    if (rows < scale) rows = scale;
    int capture_rows = skip_raw + rows < page_rows ? skip_raw + rows : page_rows;
    uint32_t line_count = (uint32_t)capture_rows * 3;
    long total = (long)capture_rows * 3 * bpl;
    uint32_t feed = o->feed_lines ? o->feed_lines : mode->feed_lines;

    int crop_start = (int)lround(o->crop_x_mm / SJ_BED_WIDTH_MM * mode->samples_per_line);
    if (crop_start < 0) crop_start = 0;
    int crop_end = (int)lround((o->crop_x_mm + o->crop_w_mm) / SJ_BED_WIDTH_MM * mode->samples_per_line);
    if (crop_end > mode->samples_per_line) crop_end = mode->samples_per_line;
    int expected_out = rows / scale > 0 ? rows / scale : 1;

    sj_log("  pass %d dpi → %d dpi, %d×%d, %.1f MB raw, about %.0f s", mode->dpi, o->dpi,
           (crop_end - crop_start) / scale, expected_out, total / 1e6,
           mode->seconds_per_page * capture_rows / page_rows);

    FILE *sink = fopen(o->raw_path, "wb");
    if (!sink) {
        sj_set_error("cannot create %s: %s", o->raw_path, strerror(errno));
        return -1;
    }

    /* every n-th 16-bit sample (≈100k) for the level histogram */
    long stride = (total / 2 / 100000 > 1 ? total / 2 / 100000 : 1) * 2;
    size_t ns = 0, ns_cap = 120000;
    uint16_t *samples = malloc(ns_cap * sizeof(uint16_t));
    uint8_t *chunk = malloc((size_t)mode->chunk_bytes);
    long received = 0;
    int rc = 0;
    int started = 0;

    if (sj_ensure_home() != 0 || sj_cancel_requested) {
        rc = -2;
        goto done;
    }
    /* Park even if the replay fails part-way: as upstream's defer does, since
     * some of the ops may already have reached the motor. */
    started = 1;
    if (sj_program_run_init(mode, line_count, feed, o->lamp_off, sj_verbose >= 2) != 0) {
        rc = -1;
        goto done;
    }

    int w = wait_for_image_data(15);
    if (w == -2) {
        rc = -2;
        goto done;
    }
    if (w == 0) {
        sj_fail(SJ_E_DEVICE, "0x100 never reached 0x33 — the CIS did not start writing DRAM");
        rc = -1;
        goto done;
    }
    {
        uint8_t vw[4];
        (void)sj_control_in(0x04, 0x18e, 0x0222, vw, 4); /* valid-word counter, as HP reads it */
    }

    double began = now_s(), last = began;
    sj_progress("capture", 0, mode->seconds_per_page * capture_rows / page_rows);
    while (received < total) {
        w = wait_for_image_data(15);
        if (w == -2) {
            rc = -2;
            break;
        }
        if (w == 0) {
            sj_log("  stream ended at %ld of %ld bytes", received, total);
            break;
        }
        int want = (int)(total - received < mode->chunk_bytes ? total - received : mode->chunk_bytes);
        if (sj_begin_bulk_read((uint32_t)want) != 0) {
            sj_log("  bulk setup: %s", sj_error());
            break;
        }
        int got = 0;
        int cr = read_chunk(chunk, want, &got);
        if (cr == -2) {
            rc = -2;
            break;
        }
        if (cr != 0) {
            sj_log("  bulk: %s", sj_error());
            break;
        }
        if (got == 0) {
            sj_log("  bulk: empty");
            break;
        }
        if (fwrite(chunk, 1, (size_t)got, sink) != (size_t)got) {
            sj_set_error("write %s: %s", o->raw_path, strerror(errno));
            rc = -1;
            break;
        }
        for (long i = 0; i + 1 < got; i += stride) {
            if (ns == ns_cap) {
                ns_cap *= 2;
                samples = realloc(samples, ns_cap * sizeof(uint16_t));
            }
            samples[ns++] = (uint16_t)(chunk[i] << 8 | chunk[i + 1]);
        }
        received += got;
        double t = now_s();
        double frac = (double)received / total;
        double eta = frac > 0.01 ? (t - began) * (1 - frac) / frac
                                 : mode->seconds_per_page * capture_rows / page_rows;
        sj_progress("capture", frac * 100, eta);
        if (t - last > 2 || received >= total) {
            last = t;
            sj_log("  %3.0f%%, about %.0f s left", frac * 100, eta);
        }
    }

done:
    fclose(sink);
    free(chunk);
    if (started || rc == -2) {
        if (sj_cancel_requested) sj_log("cancelled — returning carriage home");
        park_carriage();
    }
    r->received_bytes = received;
    r->complete = received >= total;
    if (rc == -2) {
        sj_fail(SJ_E_CANCELLED, "cancelled");
        free(samples);
        unlink(o->raw_path);
        return -1;
    }
    if (rc != 0) {
        free(samples);
        return -1;
    }
    if (received <= (long)bpl * 3) {
        free(samples);
        sj_fail(SJ_E_DEVICE, "empty frame: received %ld bytes", received);
        return -1;
    }
    if (!o->out_path) {
        free(samples);
        r->height = (int)(received / ((long)bpl * 3));
        r->width = mode->samples_per_line;
        return 0;
    }

    /* ---- decode ---- */
    const sj_shading *sh = o->shading && o->shading->width == mode->samples_per_line ? o->shading : NULL;
    if (o->shading && !sh) sj_log("  calibration was taken at a different resolution — skipping");
    uint16_t black, white;
    sj_levels(samples, ns, sh ? &sh->target : NULL, &black, &white);
    free(samples);
    sj_log("  levels: black %u, white %u, %s", black, white, o->gamma > 0 ? "custom gamma" : "sRGB");

    uint8_t *lut = malloc(65536);
    sj_tone_curve(black, white, o->gamma, lut);
    sj_decoder d = {
        .mode = mode, .scale = scale, .color = color, .shading = sh, .lut8 = lut,
        .crop_start = crop_start, .crop_end = crop_end, .skip_rows = skip_raw / scale,
        .threshold = o->kind == SJ_TEXT,
    };
    int h = sj_decode_to_png(&d, o->raw_path, o->out_path, expected_out, o->dpi);
    free(lut);
    if (h < 0) return -1;
    r->width = sj_decoder_output_width(&d);
    r->height = h;
    return 0;
}

int sj_calibrate(int dpi, const char *scratch_dir, sj_shading *out)
{
    const sj_mode *mode;
    int scale;
    if (sj_choose_mode(dpi, &mode, &scale) != 0) return -1;
    char raw[4096];
    snprintf(raw, sizeof(raw), "%s/scanjet-calibrate-%d.raw16", scratch_dir, (int)getpid());

    sj_scan_options o;
    sj_scan_options_default(&o);
    o.dpi = dpi;
    o.raw_path = raw;
    o.out_path = NULL;
    sj_scan_result r;

    sj_log("dark reference, lamp off");
    sj_progress_step = "dark";
    o.lamp_off = 1;
    o.height_mm = 20;
    if (sj_scan(&o, &r) != 0) return -1;
    uint16_t *dark[3] = {0};
    uint16_t level = 0;
    int rc = sj_shading_measure_dark(raw, mode, dark, &level);
    unlink(raw);
    if (rc != 0) return -1;
    if (sj_cancel_requested) {
        for (int c = 0; c < 3; c++) free(dark[c]);
        sj_fail(SJ_E_CANCELLED, "cancelled");
        return -1;
    }

    sj_log("white reference");
    sj_progress_step = "white";
    o.lamp_off = 0;
    o.height_mm = 297;
    if (sj_scan(&o, &r) != 0) {
        for (int c = 0; c < 3; c++) free(dark[c]);
        return -1;
    }
    rc = sj_shading_measure(raw, mode, dark, level, out);
    unlink(raw);
    for (int c = 0; c < 3; c++) free(dark[c]);
    return rc;
}
