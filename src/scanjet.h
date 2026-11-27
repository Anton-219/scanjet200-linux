/*
 * scanjet200-linux — HP Scanjet 200 (03f0:1c05, Genesys GL848+) on Linux.
 *
 * C port of the core of kropochev/scanjet200 (macOS, MIT license):
 * register access, replay of the Windows-driver init captures, capture loop,
 * frame decoding and two-point shading calibration.
 */
#ifndef SCANJET_H
#define SCANJET_H

#include <stdint.h>
#include <stddef.h>
#include <signal.h>
#include <stdio.h>

/* ---------- errors ---------- */

/* Error classes; the value is also the process exit code (docs/interface.md). */
typedef enum {
    SJ_OK = 0,
    SJ_E_FAILED = 1,      /* anything else: files, calibration sheet, installation */
    SJ_E_USAGE = 2,
    SJ_E_NOT_FOUND = 3,
    SJ_E_BUSY = 4,
    SJ_E_PERMISSION = 5,
    SJ_E_DEVICE = 6,      /* USB transfer or protocol error while talking to the scanner */
    SJ_E_CANCELLED = 130,
} sj_errcode;

/* sets the message and resets the class to SJ_E_FAILED */
void sj_set_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* sets message and class */
void sj_fail(sj_errcode code, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* prefixes the current message, keeps the class */
void sj_wrap_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
const char *sj_error(void);
sj_errcode sj_error_code(void);
const char *sj_error_name(sj_errcode code);

/* ---------- logging ---------- */

extern int sj_verbose; /* 0 quiet, 1 normal, 2 debug */
extern int sj_trace;   /* log every USB transfer to stderr */
void sj_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void sj_debug(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* ---------- machine-readable output (--json) ---------- */

extern int sj_json;                   /* JSON lines on stdout instead of text */
extern const char *sj_progress_step;  /* optional "step" field, e.g. calibration dark/white */
/* Progress event; phase is "homing", "capture", "parking" or "decode".
 * percent < 0 / eta_s < 0 are omitted. Throttled to changes of the whole percent. */
void sj_progress(const char *phase, double percent, double eta_s);
/* Writes s as a JSON string literal (with quotes) to f. */
void sj_json_str(FILE *f, const char *s);

/* ---------- cancellation (SIGINT / SIGTERM) ---------- */

extern volatile sig_atomic_t sj_cancel_requested;

/* ---------- hardware modes ---------- */

typedef struct {
    int dpi;               /* optical resolution of the pass */
    const char *resource;  /* replay program name in the data directory */
    int samples_per_line;
    uint32_t page_lines;   /* single-colour CIS lines for a full page */
    uint32_t feed_lines;   /* FEEDL from park to the top of the page */
    int chunk_bytes;
    double seconds_per_page;
} sj_mode;

#define SJ_BED_WIDTH_MM 218.0
#define SJ_BED_HEIGHT_MM 297.0

static inline int sj_mode_bytes_per_line(const sj_mode *m) { return m->samples_per_line * 2; }
static inline int sj_mode_page_rows(const sj_mode *m) { return (int)m->page_lines / 3; }

extern const sj_mode sj_modes[4];
/* Cheapest pass whose dpi is an integer multiple (<= 8) of the output dpi. */
int sj_choose_mode(int output_dpi, const sj_mode **mode, int *scale);

/* ---------- device ---------- */

int sj_dev_open(void);   /* init libusb, open + claim the scanner */
void sj_dev_close(void); /* safety cleanup (stop capture, wait for carriage), then release */

int sj_read_reg(uint16_t address, uint8_t *value);
int sj_write_reg(uint16_t address, uint8_t value);
int sj_control_in(uint8_t request, uint16_t value, uint16_t index, uint8_t *data, uint16_t length);
int sj_control_out(uint8_t request, uint16_t value, uint16_t index, const uint8_t *data, uint16_t length);
int sj_bulk_write(const uint8_t *data, int length);
/* Returns 0 and sets *got; *timed_out is set when the transfer timed out (data may be partial). */
int sj_bulk_read(uint8_t *data, int length, int timeout_ms, int *got, int *timed_out);
int sj_begin_bulk_read(uint32_t size);

/* ---------- replay programs (data/hp_<dpi>.txt + .bin) ---------- */

const char *sj_data_dir(void);
int sj_program_run_init(const sj_mode *mode, uint32_t line_count, uint32_t feed_lines,
                        int lamp_off, int verbose);
int sj_program_check(const sj_mode *mode, int *ops, int *start_index); /* parse only */

/* ---------- shading ---------- */

typedef struct {
    int width;
    uint16_t target;     /* level white maps to */
    uint16_t dark_level; /* level black maps to (0 without dark profile) */
    uint16_t *white[3];  /* [channel][column] */
    uint16_t *dark[3];   /* NULL without dark profile */
} sj_shading;

void sj_shading_free(sj_shading *s);
int sj_shading_save(const sj_shading *s, const char *path);
int sj_shading_load(sj_shading *s, const char *path);
int sj_shading_measure_dark(const char *raw_path, const sj_mode *mode,
                            uint16_t *dark_out[3], uint16_t *level_out);
int sj_shading_measure(const char *raw_path, const sj_mode *mode,
                       uint16_t *dark[3], uint16_t dark_level, sj_shading *out);
const char *sj_state_dir(void);
void sj_shading_path(const sj_mode *mode, char *buf, size_t len);

/* ---------- scanning ---------- */

typedef enum { SJ_COLOR, SJ_GRAY, SJ_TEXT } sj_kind;

typedef struct {
    int dpi;
    sj_kind kind;
    double crop_x_mm, crop_y_mm, crop_w_mm, height_mm;
    uint32_t feed_lines;   /* 0 = mode default */
    double gamma;          /* <= 0 = sRGB */
    int lamp_off;
    const sj_shading *shading; /* may be NULL */
    const char *raw_path;  /* scratch file for the 16-bit CIS dump */
    const char *out_path;  /* PNG; NULL = capture only */
} sj_scan_options;

typedef struct {
    int width, height;
    long received_bytes;
    int complete;          /* 0 when the data stream ended early (shorter image) */
} sj_scan_result;

void sj_scan_options_default(sj_scan_options *o);
int sj_ensure_home(void);
int sj_scan(const sj_scan_options *o, sj_scan_result *r);
int sj_calibrate(int dpi, const char *scratch_dir, sj_shading *out);
int sj_wait_for_home(double timeout_s);

/* ---------- image (decode.c) ---------- */

typedef struct {
    const sj_mode *mode;
    int scale, color;
    const sj_shading *shading;
    const uint8_t *lut8; /* 65536 entries */
    int crop_start, crop_end, skip_rows;
    int threshold;       /* text: 8-bit gray, >= 180 → white */
} sj_decoder;

void sj_tone_curve(uint16_t black, uint16_t white, double gamma, uint8_t *lut8);
void sj_levels(uint16_t *samples, size_t n, const uint16_t *calibrated_white,
               uint16_t *black, uint16_t *white);
int sj_decoder_output_width(const sj_decoder *d);
/* Decode raw → PNG. Returns rows written or -1. */
int sj_decode_to_png(const sj_decoder *d, const char *raw_path, const char *png_path,
                     int expected_rows, int dpi);

#endif
