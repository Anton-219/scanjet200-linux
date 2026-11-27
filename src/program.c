/*
 * Init sequences captured from the Windows driver, replayed byte for byte up to
 * the 0x0F=0xFF write that starts capture. Only frame height (LINCNT, 0x25..0x27),
 * feed (FEEDL, 0x3d..0x3f) and optionally the lamp (0x03 bit 4) are patched.
 *
 * Text format, one op per line:
 *   CO req value index offset length   control OUT, payload from .bin
 *   CI req value index length          control IN (reply ignored)
 *   BO offset length                   bulk OUT, payload from .bin
 *   BI length                          bulk IN (drained)
 */
#include "scanjet.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef SJ_DATADIR
#define SJ_DATADIR "/usr/local/share/scanjet200"
#endif

typedef enum { OP_CO, OP_CI, OP_BO, OP_BI } op_kind;

typedef struct {
    op_kind kind;
    uint8_t request;
    uint16_t value, index;
    int offset, length;
} op;

typedef struct {
    op *ops;
    int count;
    uint8_t *blobs;
    long blob_len;
    int start_index, line_count_index, feed_index;
} program;

static int file_exists(const char *path) { return access(path, R_OK) == 0; }

const char *sj_data_dir(void)
{
    static char dir[PATH_MAX + 32];
    if (dir[0]) return dir;
    const char *env = getenv("SCANJET_DATA_DIR");
    char probe[PATH_MAX + 32];
    if (env && *env) {
        snprintf(dir, sizeof(dir), "%s", env);
        return dir;
    }
    /* Next to the binary (development tree): <exe dir>/data or <exe dir>/../data */
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = 0;
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = 0;
            const char *cands[] = {"%s/data", "%s/../data"};
            for (int i = 0; i < 2; i++) {
                snprintf(probe, sizeof(probe), cands[i], exe);
                char test[PATH_MAX + 48];
                snprintf(test, sizeof(test), "%s/hp_300.txt", probe);
                if (file_exists(test)) {
                    snprintf(dir, sizeof(dir), "%s", probe);
                    return dir;
                }
            }
        }
    }
    snprintf(dir, sizeof(dir), "%s", SJ_DATADIR);
    return dir;
}

static uint8_t *read_file(const char *path, long *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)n + 1);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    if (buf) {
        buf[n] = 0;
        *len = n;
    }
    return buf;
}

static void program_free(program *p)
{
    free(p->ops);
    free(p->blobs);
    memset(p, 0, sizeof(*p));
}

static int program_load(const sj_mode *mode, program *p)
{
    memset(p, 0, sizeof(*p));
    p->start_index = p->line_count_index = p->feed_index = -1;

    char path[PATH_MAX + 64];
    long text_len = 0;
    snprintf(path, sizeof(path), "%s/%s.txt", sj_data_dir(), mode->resource);
    char *text = (char *)read_file(path, &text_len);
    if (!text) {
        sj_set_error("missing replay program %s (set SCANJET_DATA_DIR?)", path);
        return -1;
    }
    snprintf(path, sizeof(path), "%s/%s.bin", sj_data_dir(), mode->resource);
    p->blobs = read_file(path, &p->blob_len);
    if (!p->blobs) {
        free(text);
        sj_set_error("missing replay data %s", path);
        return -1;
    }

    int cap = 0;
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        op o = {0};
        char kind[4] = {0};
        unsigned req = 0, value = 0, index = 0;
        int off = 0, len = 0;
        if (sscanf(line, "%3s", kind) != 1) continue;
        if (strcmp(kind, "CO") == 0) {
            if (sscanf(line, "CO %u %u %u %d %d", &req, &value, &index, &off, &len) != 5) continue;
            o.kind = OP_CO;
        } else if (strcmp(kind, "CI") == 0) {
            if (sscanf(line, "CI %u %u %u %d", &req, &value, &index, &len) != 4) continue;
            o.kind = OP_CI;
        } else if (strcmp(kind, "BO") == 0) {
            if (sscanf(line, "BO %d %d", &off, &len) != 2) continue;
            o.kind = OP_BO;
        } else if (strcmp(kind, "BI") == 0) {
            if (sscanf(line, "BI %d", &len) != 1) continue;
            o.kind = OP_BI;
        } else {
            continue;
        }
        if ((o.kind == OP_CO || o.kind == OP_BO) && (off < 0 || len < 0 || off + len > p->blob_len)) {
            free(text);
            program_free(p);
            sj_set_error("%s: op %d points outside the .bin", mode->resource, p->count);
            return -1;
        }
        o.request = (uint8_t)req;
        o.value = (uint16_t)value;
        o.index = (uint16_t)index;
        o.offset = off;
        o.length = len;

        if (o.kind == OP_CO && o.request == 0x04 && o.value == 0x83 && p->start_index < 0) {
            for (int i = off; i + 1 < off + len; i += 2) {
                if (p->blobs[i] == 0x0f && p->blobs[i + 1] == 0xff && len == 2) p->start_index = p->count;
                if (p->blobs[i] == 0x25) p->line_count_index = p->count;
                if (p->blobs[i] == 0x3d) p->feed_index = p->count;
            }
        }
        if (p->count == cap) {
            cap = cap ? cap * 2 : 1024;
            op *grown = realloc(p->ops, (size_t)cap * sizeof(op));
            if (!grown) {
                free(text);
                program_free(p);
                sj_set_error("out of memory");
                return -1;
            }
            p->ops = grown;
        }
        p->ops[p->count++] = o;
    }
    free(text);

    if (p->start_index < 0) {
        program_free(p);
        sj_set_error("program %s has no 0x0F=0xFF write", mode->resource);
        return -1;
    }
    return 0;
}

int sj_program_check(const sj_mode *mode, int *ops, int *start_index)
{
    program p;
    if (program_load(mode, &p) != 0) return -1;
    *ops = p.count;
    *start_index = p.start_index;
    program_free(&p);
    return 0;
}

static void patch_op(program *p, int index, const int regs[3], const uint8_t values[3])
{
    if (index < 0 || index >= p->start_index || p->ops[index].kind != OP_CO) return;
    op *o = &p->ops[index];
    for (int i = o->offset; i + 1 < o->offset + o->length; i += 2)
        for (int r = 0; r < 3; r++)
            if (p->blobs[i] == regs[r]) p->blobs[i + 1] = values[r];
}

int sj_program_run_init(const sj_mode *mode, uint32_t line_count, uint32_t feed_lines,
                        int lamp_off, int verbose)
{
    program p;
    if (program_load(mode, &p) != 0) return -1;

    const int lincnt[3] = {0x25, 0x26, 0x27};
    const uint8_t lincnt_v[3] = {(uint8_t)(line_count >> 16), (uint8_t)(line_count >> 8), (uint8_t)line_count};
    patch_op(&p, p.line_count_index, lincnt, lincnt_v);
    const int feedl[3] = {0x3d, 0x3e, 0x3f};
    const uint8_t feedl_v[3] = {(uint8_t)(feed_lines >> 16), (uint8_t)(feed_lines >> 8), (uint8_t)feed_lines};
    patch_op(&p, p.feed_index, feedl, feedl_v);

    /* LAMPPWR (0x03 bit 4) off keeps the CIS LEDs dark: the frame is the black level. */
    if (lamp_off) {
        for (int k = 0; k < p.start_index; k++) {
            op *o = &p.ops[k];
            if (o->kind != OP_CO || o->request != 0x04 || o->value != 0x83) continue;
            for (int i = o->offset; i + 1 < o->offset + o->length; i += 2)
                if (p.blobs[i] == 0x03) p.blobs[i + 1] &= (uint8_t)~0x10;
        }
    }

    if (verbose)
        sj_log("  init %s: %d ops, LINCNT=%u FEEDL=%u%s", mode->resource, p.start_index + 1,
               line_count, feed_lines, lamp_off ? ", lamp off" : "");

    uint8_t scratch[65536];
    int rc = 0;
    for (int k = 0; k <= p.start_index && rc == 0; k++) {
        op *o = &p.ops[k];
        switch (o->kind) {
        case OP_CO:
            if (o->request != 0x04 && o->request != 0x0c) break;
            if (sj_control_out(o->request, o->value, o->index, p.blobs + o->offset, (uint16_t)o->length) != 0) {
                char msg[512];
                snprintf(msg, sizeof(msg), "%s", sj_error());
                sj_set_error("replay op %d (control out): %s", k, msg);
                rc = -1;
            }
            break;
        case OP_CI:
            if (o->request != 0x04 && o->request != 0x0c) break;
            (void)sj_control_in(o->request, o->value, o->index, scratch,
                                (uint16_t)(o->length < (int)sizeof(scratch) ? o->length : (int)sizeof(scratch)));
            break;
        case OP_BO:
            if (sj_bulk_write(p.blobs + o->offset, o->length) != 0) {
                char msg[512];
                snprintf(msg, sizeof(msg), "%s", sj_error());
                sj_set_error("replay op %d (bulk out): %s", k, msg);
                rc = -1;
            }
            break;
        case OP_BI: {
            /* Drain AHB replies; left in the pipe they would prefix the frame. */
            uint8_t *buf = o->length <= (int)sizeof(scratch) ? scratch : malloc((size_t)o->length);
            if (buf) {
                int got = 0, to = 0;
                (void)sj_bulk_read(buf, o->length, 2000, &got, &to);
                if (buf != scratch) free(buf);
            }
            break;
        }
        }
    }
    program_free(&p);
    return rc;
}
