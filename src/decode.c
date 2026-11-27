/* Raw CIS frame → pixels: un-mirror, shading, downsample, tone curve, PNG.
 * Raw layout: per RGB row three single-colour lines (R, G, B), each
 * samples_per_line big-endian 16-bit samples, sensor order mirrored. */
#include "scanjet.h"
#include "scanjet_png.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---------- tone ---------- */

void sj_tone_curve(uint16_t black, uint16_t white, double gamma, uint8_t *lut8)
{
    double lo = black;
    double span = (double)white - lo;
    if (span < 1.0) span = 1.0;
    memset(lut8, 0, 65536);
    for (int v = (int)black + 1; v < 65536; v++) {
        double linear = ((double)v - lo) / span;
        if (linear > 1.0) linear = 1.0;
        double enc;
        if (gamma > 0)
            enc = pow(linear, 1.0 / gamma);
        else
            enc = linear <= 0.0031308 ? 12.92 * linear : 1.055 * pow(linear, 1.0 / 2.4) - 0.055;
        double x = round(enc * 255.0);
        lut8[v] = (uint8_t)(x < 0 ? 0 : x > 255 ? 255 : x);
    }
}

static int cmp_u16(const void *a, const void *b)
{
    return (int)*(const uint16_t *)a - (int)*(const uint16_t *)b;
}

/* Without calibration: 2nd/98th percentile. With it: white is the target and
 * black a fixed 10% floor, so a blank sheet does not get stretched into noise. */
void sj_levels(uint16_t *samples, size_t n, const uint16_t *calibrated_white,
               uint16_t *black, uint16_t *white)
{
    if (n == 0) {
        *black = 0;
        *white = 65535;
        return;
    }
    qsort(samples, n, sizeof(uint16_t), cmp_u16);
    if (!calibrated_white) {
        *black = samples[n * 2 / 100];
        *white = samples[n * 98 / 100];
        return;
    }
    uint16_t floor_ = (uint16_t)(*calibrated_white / 10);
    uint16_t p = samples[n / 200];
    *black = p < floor_ ? p : floor_;
    *white = *calibrated_white;
}

/* ---------- shading ---------- */

void sj_shading_free(sj_shading *s)
{
    for (int c = 0; c < 3; c++) {
        free(s->white[c]);
        free(s->dark[c]);
    }
    memset(s, 0, sizeof(*s));
}

const char *sj_state_dir(void)
{
    static char dir[PATH_MAX];
    if (dir[0]) return dir;
    const char *env = getenv("SCANJET_STATE_DIR");
    if (env && *env) {
        snprintf(dir, sizeof(dir), "%s", env);
    } else if (geteuid() == 0) {
        snprintf(dir, sizeof(dir), "/var/lib/scanjet200");
    } else {
        const char *xdg = getenv("XDG_DATA_HOME");
        const char *home = getenv("HOME");
        if (xdg && *xdg)
            snprintf(dir, sizeof(dir), "%s/scanjet200", xdg);
        else
            snprintf(dir, sizeof(dir), "%s/.local/share/scanjet200", home ? home : ".");
    }
    return dir;
}

void sj_shading_path(const sj_mode *mode, char *buf, size_t len)
{
    snprintf(buf, len, "%s/shading-%d.bin", sj_state_dir(), mode->dpi);
}

static int mkdir_p(const char *path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

static void put16(FILE *f, uint16_t v)
{
    fputc(v & 0xff, f);
    fputc(v >> 8, f);
}

/* Same file layout as upstream: "SJSH", width, target, white[3][w],
 * then optionally "DARK", darkLevel, dark[3][w]; little-endian. */
int sj_shading_save(const sj_shading *s, const char *path)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = 0;
        if (mkdir_p(dir) != 0) {
            sj_set_error("cannot create %s: %s", dir, strerror(errno));
            return -1;
        }
    }
    char tmp[PATH_MAX + 8];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        sj_set_error("cannot write %s: %s", tmp, strerror(errno));
        return -1;
    }
    fwrite("SJSH", 1, 4, f);
    put16(f, (uint16_t)s->width);
    put16(f, s->target);
    for (int c = 0; c < 3; c++)
        for (int x = 0; x < s->width; x++) put16(f, s->white[c][x]);
    if (s->dark[0]) {
        fwrite("DARK", 1, 4, f);
        put16(f, s->dark_level);
        for (int c = 0; c < 3; c++)
            for (int x = 0; x < s->width; x++) put16(f, s->dark[c][x]);
    }
    if (fclose(f) != 0 || rename(tmp, path) != 0) {
        sj_set_error("cannot write %s: %s", path, strerror(errno));
        return -1;
    }
    return 0;
}

int sj_shading_load(sj_shading *s, const char *path)
{
    memset(s, 0, sizeof(*s));
    FILE *f = fopen(path, "rb");
    if (!f) {
        sj_set_error("no calibration at %s", path);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)n);
    int ok = b && n > 8 && fread(b, 1, (size_t)n, f) == (size_t)n && memcmp(b, "SJSH", 4) == 0;
    fclose(f);
    if (!ok) {
        free(b);
        sj_set_error("%s is not a calibration file", path);
        return -1;
    }
#define W16(o) ((uint16_t)(b[(o)] | (b[(o) + 1] << 8)))
    int width = W16(4);
    if (width <= 0 || n < 8 + width * 6) {
        free(b);
        sj_set_error("%s is truncated", path);
        return -1;
    }
    s->width = width;
    s->target = W16(6);
    for (int c = 0; c < 3; c++) {
        s->white[c] = malloc((size_t)width * 2);
        for (int x = 0; x < width; x++) s->white[c][x] = W16(8 + (c * width + x) * 2);
    }
    long ds = 8 + (long)width * 6;
    if (n >= ds + 6 + width * 6 && memcmp(b + ds, "DARK", 4) == 0) {
        s->dark_level = W16(ds + 4);
        for (int c = 0; c < 3; c++) {
            s->dark[c] = malloc((size_t)width * 2);
            for (int x = 0; x < width; x++) s->dark[c][x] = W16(ds + 6 + (c * width + x) * 2);
        }
    }
#undef W16
    free(b);
    return 0;
}

static long raw_rows(const char *raw_path, const sj_mode *mode)
{
    struct stat st;
    if (stat(raw_path, &st) != 0) return 0;
    return (long)(st.st_size / ((long)sj_mode_bytes_per_line(mode) * 3));
}

/* Mean of every step-th RGB row in [lo, hi), per channel and column. */
static int column_means(const char *raw_path, const sj_mode *mode, long lo, long hi, int step,
                        uint16_t *out[3])
{
    int width = mode->samples_per_line;
    int bpl = sj_mode_bytes_per_line(mode);
    FILE *f = fopen(raw_path, "rb");
    if (!f) {
        sj_set_error("cannot open %s", raw_path);
        return -1;
    }
    uint64_t *sums = calloc((size_t)width * 3, sizeof(uint64_t));
    uint8_t *line = malloc((size_t)bpl);
    uint64_t count = 0;
    int rc = 0;
    for (long row = 0; row < hi && rc == 0; row++) {
        int use = row >= lo && row % step == 0;
        for (int c = 0; c < 3; c++) {
            if (fread(line, 1, (size_t)bpl, f) != (size_t)bpl) {
                sj_set_error("raw frame ended on row %ld", row);
                rc = -1;
                break;
            }
            if (!use) continue;
            uint64_t *s = sums + (size_t)c * width;
            for (int x = 0; x < width; x++) s[x] += (uint16_t)(line[x * 2] << 8 | line[x * 2 + 1]);
        }
        if (use && rc == 0) count++;
    }
    fclose(f);
    free(line);
    if (rc == 0) {
        if (count == 0) count = 1;
        for (int c = 0; c < 3; c++) {
            out[c] = malloc((size_t)width * 2);
            for (int x = 0; x < width; x++) {
                uint64_t m = sums[(size_t)c * width + x] / count;
                out[c][x] = (uint16_t)(m > 65535 ? 65535 : m);
            }
        }
    }
    free(sums);
    return rc;
}

static uint16_t median_u16(const uint16_t *v, int n)
{
    uint16_t *copy = malloc((size_t)n * 2);
    memcpy(copy, v, (size_t)n * 2);
    qsort(copy, (size_t)n, 2, cmp_u16);
    uint16_t m = copy[n / 2];
    free(copy);
    return m;
}

int sj_shading_measure_dark(const char *raw_path, const sj_mode *mode,
                            uint16_t *dark_out[3], uint16_t *level_out)
{
    long rows = raw_rows(raw_path, mode);
    if (rows <= 60) {
        sj_set_error("dark pass is too short: %ld rows", rows);
        return -1;
    }
    if (column_means(raw_path, mode, 20, rows, 1, dark_out) != 0) return -1;
    uint16_t level = median_u16(dark_out[1], mode->samples_per_line);
    if (level >= 16384) {
        for (int c = 0; c < 3; c++) free(dark_out[c]);
        sj_set_error("dark pass is bright (median %u) — the lamp did not switch off", level);
        return -1;
    }
    *level_out = level;
    return 0;
}

int sj_shading_measure(const char *raw_path, const sj_mode *mode,
                       uint16_t *dark[3], uint16_t dark_level, sj_shading *out)
{
    memset(out, 0, sizeof(*out));
    int width = mode->samples_per_line;
    long rows = raw_rows(raw_path, mode);
    if (rows <= 100) {
        sj_set_error("calibration needs a full page (%ld rows)", rows);
        return -1;
    }
    if (column_means(raw_path, mode, rows * 15 / 100, rows * 85 / 100, 3, out->white) != 0) return -1;
    out->width = width;
    out->target = median_u16(out->white[1], width);
    uint32_t need = 2u * (dark ? dark_level : 0);
    if (need > 65535) need = 65535;
    if (need < 4096) need = 4096;
    if (out->target <= need) {
        sj_shading_free(out);
        sj_set_error("sheet is too dark — white reference failed (median %u)", median_u16(out->white[1], width));
        return -1;
    }
    int low = 0;
    for (int x = 0; x < width; x++)
        if (out->white[1][x] < out->target / 2) low++;
    if (low > width / 10)
        sj_log("  warning: %d columns have almost no signal, the sheet does not cover the full width", low);
    if (dark) {
        for (int c = 0; c < 3; c++) {
            out->dark[c] = malloc((size_t)width * 2);
            memcpy(out->dark[c], dark[c], (size_t)width * 2);
        }
        out->dark_level = dark_level;
    }
    return 0;
}

/* out = base + (raw − dark) · (target − base) / (white − dark), 16.16 fixed point. */
typedef struct {
    int width;
    int base;
    int32_t *dark[3];
    int64_t *gain[3];
} correction;

static void correction_init(correction *k, const sj_shading *s)
{
    k->width = s->width;
    k->base = s->dark[0] ? s->dark_level : 0;
    int span = (int)s->target - k->base;
    for (int c = 0; c < 3; c++) {
        k->dark[c] = malloc((size_t)s->width * sizeof(int32_t));
        k->gain[c] = malloc((size_t)s->width * sizeof(int64_t));
        for (int x = 0; x < s->width; x++) {
            int black = s->dark[0] ? s->dark[c][x] : 0;
            int white = (int)s->white[c][x] - black;
            k->dark[c][x] = k->base;
            k->gain[c][x] = 1 << 16;
            if (white > 256 && span > 0) {
                k->dark[c][x] = black;
                k->gain[c][x] = ((int64_t)span << 16) / white;
            }
        }
    }
}

static void correction_free(correction *k)
{
    for (int c = 0; c < 3; c++) {
        free(k->dark[c]);
        free(k->gain[c]);
    }
}

static inline uint16_t correction_apply(const correction *k, int raw, int c, int x)
{
    int64_t v = k->base + (((int64_t)(raw - k->dark[c][x]) * k->gain[c][x]) >> 16);
    return (uint16_t)(v < 0 ? 0 : v > 65535 ? 65535 : v);
}

/* ---------- decoder ---------- */

int sj_decoder_output_width(const sj_decoder *d)
{
    int w = (d->crop_end - d->crop_start) / d->scale;
    return w < 1 ? 1 : w;
}

int sj_decode_to_png(const sj_decoder *d, const char *raw_path, const char *png_path,
                     int expected_rows, int dpi)
{
    const sj_mode *m = d->mode;
    int width = m->samples_per_line;
    int bpl = sj_mode_bytes_per_line(m);
    int out_w = sj_decoder_output_width(d);
    int channels = d->color && !d->threshold ? 3 : 1;
    int acc_ch = d->color ? 3 : 1;
    int scale = d->scale;
    uint32_t divisor = (uint32_t)(scale * scale);

    FILE *f = fopen(raw_path, "rb");
    if (!f) {
        sj_set_error("cannot open %s", raw_path);
        return -1;
    }
    setvbuf(f, NULL, _IOFBF, 8 << 20);

    correction k;
    int use_shading = d->shading && d->shading->width == width;
    if (use_shading) correction_init(&k, d->shading);

    uint32_t ppm = (uint32_t)lround(dpi / 0.0254);
    ScanjetPNGWriter *png = scanjet_png_open(png_path, (uint32_t)out_w, (uint32_t)(expected_rows > 0 ? expected_rows : 1),
                                             channels, 8, ppm);
    if (!png) {
        fclose(f);
        if (use_shading) correction_free(&k);
        sj_set_error("PNG: %s", scanjet_png_last_error());
        return -1;
    }

    uint8_t *line = malloc((size_t)bpl);
    uint16_t *planes = malloc((size_t)width * 3 * sizeof(uint16_t));
    uint32_t *accum = calloc((size_t)out_w * acc_ch, sizeof(uint32_t));
    uint8_t *out = malloc((size_t)out_w * 3);
    int rows_in_accum = 0, skipped = 0, written = 0, rc = 0;

    for (;;) {
        int got_row = 1;
        for (int c = 0; c < 3; c++) {
            if (fread(line, 1, (size_t)bpl, f) != (size_t)bpl) {
                got_row = 0;
                break;
            }
            uint16_t *pl = planes + (size_t)c * width;
            for (int x = 0; x < width; x++) {
                int sensor = width - 1 - x;
                int v = line[sensor * 2] << 8 | line[sensor * 2 + 1];
                pl[x] = use_shading ? correction_apply(&k, v, c, sensor) : (uint16_t)v;
            }
        }
        if (!got_row) break;
        if (sj_cancel_requested) {
            sj_fail(SJ_E_CANCELLED, "cancelled");
            rc = -1;
            break;
        }

        for (int ox = 0; ox < out_w; ox++) {
            int from = d->crop_start + ox * scale;
            if (d->color) {
                for (int c = 0; c < 3; c++) {
                    uint32_t sum = 0;
                    const uint16_t *pl = planes + (size_t)c * width;
                    for (int s = 0; s < scale; s++) {
                        int x = from + s;
                        if (x < d->crop_end) sum += pl[x];
                    }
                    accum[ox * 3 + c] += sum;
                }
            } else {
                uint32_t sum = 0;
                for (int s = 0; s < scale; s++) {
                    int x = from + s;
                    if (x < d->crop_end) {
                        uint32_t r = planes[x], g = planes[width + x], b = planes[2 * width + x];
                        sum += (r * 77 + g * 150 + b * 29) >> 8;
                    }
                }
                accum[ox] += sum;
            }
        }
        if (++rows_in_accum < scale) continue;

        if (skipped < d->skip_rows) {
            skipped++;
        } else {
            size_t n = (size_t)out_w * acc_ch;
            for (size_t i = 0; i < n; i++) {
                uint32_t v = accum[i] / divisor;
                out[i] = d->lut8[v > 65535 ? 65535 : v];
            }
            if (d->threshold) {
                /* text: luma ≥ 180 → white, else black */
                for (int ox = 0; ox < out_w; ox++) {
                    int y = acc_ch == 3 ? (77 * out[ox * 3] + 150 * out[ox * 3 + 1] + 29 * out[ox * 3 + 2]) >> 8
                                        : out[ox];
                    out[ox] = y >= 180 ? 255 : 0;
                }
            }
            if (scanjet_png_write_row(png, out, (size_t)out_w * channels) != 0) {
                sj_set_error("PNG: %s", scanjet_png_last_error());
                rc = -1;
                break;
            }
            written++;
            if (expected_rows > 0) sj_progress("decode", 100.0 * written / expected_rows, -1);
            if (expected_rows > 0 && written >= expected_rows) break;
        }
        memset(accum, 0, (size_t)out_w * acc_ch * sizeof(uint32_t));
        rows_in_accum = 0;
    }

    fclose(f);
    free(line);
    free(planes);
    free(accum);
    free(out);
    if (use_shading) correction_free(&k);
    if (scanjet_png_close(png) != 0 && rc == 0) {
        sj_set_error("PNG: %s", scanjet_png_last_error());
        rc = -1;
    }
    if (rc != 0) {
        unlink(png_path);
        return -1;
    }
    return written;
}
