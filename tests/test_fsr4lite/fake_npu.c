// Stands in for runtime/third_party/fsr4lite/fsr4_qnn.c on the PC: the same calls, the network description worked through on the
// processor instead of a Hexagon NPU. Slow and plain on purpose: what it gives is the reference.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fsr4_qnn.h"
#include "fsr4lite_port.h"

struct wl_fsr4_qnn {
    uint8_t *mem;
    uint8_t *wpk;
    uint64_t in_offs[2], out_offs[2];
    int runs;
};
static char g_err[96] = "none";
int g_fake_npu_refuse_signed, g_fake_npu_fail, g_fake_npu_runs;

const char *wl_fsr4_qnn_last_error(void) { return g_err; }
int wl_fsr4_qnn_set_power_mode(const char *m) { (void)m; return 1; }
void wl_fsr4_qnn_hold_power_mode(const char *m) { (void)m; }
void wl_fsr4_pin_worker_non_prime(const char *n) { (void)n; }
void *wl_fsr4_qnn_ahb(const wl_fsr4_qnn *q) { (void)q; return NULL; }
void *wl_fsr4_qnn_mapped(const wl_fsr4_qnn *q) { return q->mem; }

wl_fsr4_qnn *wl_fsr4_qnn_init_wpack_layout(const char *dir, const uint8_t *wpk, size_t wpk_sz, const char *cache_name, const char *graph_name,
                                           const char *power_mode, size_t total, const uint64_t in_offs[2], const uint64_t out_offs[2]) {
    (void)dir; (void)power_mode;
    if (g_fake_npu_refuse_signed && strstr(graph_name, "s8")) {
        snprintf(g_err, sizeof g_err, "refused on purpose");
        return NULL;
    }
    WlWpkHeader h;
    memcpy(&h, wpk, sizeof h);
    if (wpk_sz != sizeof h + WL_FSR4_PASS0_WB_BYTES + h.num_tensors * sizeof(WlWpkTensor) + h.num_ops * sizeof(WlWpkOp) + h.payload_bytes) return NULL;
    wl_fsr4_qnn *q = calloc(1, sizeof *q);
    q->mem = calloc(1, total);
    q->wpk = malloc(wpk_sz);
    memcpy(q->wpk, wpk, wpk_sz);
    memcpy(q->in_offs, in_offs, sizeof q->in_offs);
    memcpy(q->out_offs, out_offs, sizeof q->out_offs);
    mlr_fsr4l_log(4, "fake NPU", "%s: %ux%u", cache_name, h.in_w, h.in_h);
    return q;
}
wl_fsr4_qnn *wl_fsr4_qnn_init_wpack_urgent(const char *dir, const uint8_t *wpk, size_t wpk_sz, const char *cache_name, const char *graph_name,
                                           const char *power_mode, size_t total, const uint64_t in_offs[2], const uint64_t out_offs[2]) {
    return wl_fsr4_qnn_init_wpack_layout(dir, wpk, wpk_sz, cache_name, graph_name, power_mode, total, in_offs, out_offs);
}
void wl_fsr4_qnn_free(wl_fsr4_qnn *q) {
    if (!q) return;
    free(q->mem);
    free(q->wpk);
    free(q);
}

static int is_signed(uint32_t kind) { return kind >= WPK_TK_APP_WRITE_S8; }
static int get(const WlWpkTensor *t, const uint8_t *d, size_t i) {
    return (is_signed(t->kind) ? ((const int8_t *)d)[i] : d[i]) + t->offset;
}
static void put(const WlWpkTensor *t, uint8_t *d, size_t i, double real) {
    const double v = floor(real / t->scale + 0.5) - t->offset;
    if (is_signed(t->kind)) ((int8_t *)d)[i] = (int8_t)(v < -128 ? -128 : v > 127 ? 127 : v);
    else d[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

int wl_fsr4_qnn_exec_offsets_zc(wl_fsr4_qnn *q, int slot, uint64_t in_off, uint32_t in_bytes, uint64_t out_off, uint32_t out_bytes,
                                int zero_copy, double *out_ms) {
    (void)zero_copy;
    g_fake_npu_runs++;
    if (g_fake_npu_fail) return 0;
    if (in_off != q->in_offs[slot] || out_off != q->out_offs[slot]) abort();
    WlWpkHeader h;
    memcpy(&h, q->wpk, sizeof h);
    const WlWpkTensor *T = (const WlWpkTensor *)(q->wpk + sizeof h + WL_FSR4_PASS0_WB_BYTES);
    const WlWpkOp *O = (const WlWpkOp *)(T + h.num_tensors);
    const uint8_t *pay = (const uint8_t *)(O + h.num_ops);
    uint8_t *D[256] = {0};
    for (uint32_t i = 0; i < h.num_tensors; i++) {
        const WlWpkTensor *t = &T[i];
        const size_t n = (size_t)t->dims[0] * (t->rank > 1 ? t->dims[1] : 1) * (t->rank > 2 ? t->dims[2] : 1) * (t->rank > 3 ? t->dims[3] : 1);
        if (t->kind == WPK_TK_STATIC_U8 || t->kind == WPK_TK_STATIC_S8 || t->kind == WPK_TK_STATIC_S32) D[i] = (uint8_t *)pay + t->data_offset;
        else if (i == h.in_tid) { if (n != in_bytes) abort(); D[i] = q->mem + in_off; }
        else if (i == h.out_tid) { if (n != out_bytes) abort(); D[i] = q->mem + out_off; }
        else D[i] = malloc(n);
    }
    for (uint32_t k = 0; k < h.num_ops; k++) {
        const WlWpkOp *o = &O[k];
        const WlWpkTensor *a = &T[o->in_ids[0]], *r = &T[o->out_id];
        const uint8_t *da = D[o->in_ids[0]];
        uint8_t *dr = D[o->out_id];
        const int H = (int)r->dims[1], W = (int)r->dims[2], C = (int)r->dims[3];
        const int aH = (int)a->dims[1], aW = (int)a->dims[2], aC = (int)a->dims[3];
#define A(y, x, c) (((size_t)(y) * aW + (x)) * aC + (c))
#define R(y, x, c) (((size_t)(y) * W + (x)) * C + (c))
        if (o->op_type == WPK_OP_CONV2D) {
            const WlWpkTensor *w = &T[o->in_ids[1]], *b = &T[o->in_ids[2]];
            const uint8_t *dw = D[o->in_ids[1]];
            const int32_t *db = (const int32_t *)D[o->in_ids[2]];
            const int kh = (int)w->dims[0], kw = (int)w->dims[1], s = (int)o->p0, p = (int)o->p1;
            if ((int)w->dims[2] != aC || (int)w->dims[3] != C || (aH + 2 * p - kh) / s + 1 != H || (aW + 2 * p - kw) / s + 1 != W) abort();
            int *wi = malloc(sizeof(int) * (size_t)(kh * kw * aC * C));
            for (int i = 0; i < kh * kw * aC * C; i++) wi[i] = get(w, dw, (size_t)i);
#pragma omp parallel for
            for (int y = 0; y < H; y++) {
                int acc[64];
                for (int x = 0; x < W; x++) {
                    memset(acc, 0, sizeof acc);
                    for (int j = 0; j < kh; j++) for (int i = 0; i < kw; i++) {
                        const int yy = y * s - p + j, xx = x * s - p + i;
                        if (yy < 0 || xx < 0 || yy >= aH || xx >= aW) continue;
                        for (int ci = 0; ci < aC; ci++) {
                            const int v = get(a, da, A(yy, xx, ci));
                            const int *ww = &wi[((j * kw + i) * aC + ci) * C];
                            for (int c = 0; c < C; c++) acc[c] += v * ww[c];
                        }
                    }
                    for (int c = 0; c < C; c++) put(r, dr, R(y, x, c), acc[c] * (double)a->scale * w->scale + db[c] * (double)b->scale);
                }
            }
            free(wi);
        } else if (o->op_type == WPK_OP_RELU || o->op_type == WPK_OP_CONVERT) {
            for (size_t i = 0; i < (size_t)H * W * C; i++) {
                const double v = get(a, da, i) * (double)a->scale;
                put(r, dr, i, o->op_type == WPK_OP_RELU && v < 0 ? 0 : v);
            }
        } else if (o->op_type == WPK_OP_ADD) {
            const WlWpkTensor *b = &T[o->in_ids[1]];
            for (size_t i = 0; i < (size_t)H * W * C; i++) put(r, dr, i, get(a, da, i) * (double)a->scale + get(b, D[o->in_ids[1]], i) * (double)b->scale);
        } else if (o->op_type == WPK_OP_CONCAT) {
            const WlWpkTensor *b = &T[o->in_ids[1]];
            const int bC = (int)b->dims[3];
            if (aC + bC != C || o->p0 != 3) abort();
            for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
                for (int c = 0; c < aC; c++) put(r, dr, R(y, x, c), get(a, da, A(y, x, c)) * (double)a->scale);
                for (int c = 0; c < bC; c++) put(r, dr, R(y, x, aC + c), get(b, D[o->in_ids[1]], ((size_t)y * W + x) * bC + c) * (double)b->scale);
            }
        } else if (o->op_type == WPK_OP_SLICE_CH || o->op_type == WPK_OP_SLICE_HW) {
            const int hw = o->op_type == WPK_OP_SLICE_HW;
            const int y0 = hw ? (int)o->p0 : 0, x0 = hw ? (int)o->p2 : 0, c0 = hw ? 0 : (int)o->p0;
            if (hw ? ((int)(o->p1 - o->p0) != H || (int)(o->p3 - o->p2) != W) : ((int)(o->p1 - o->p0) != C)) abort();
            for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) for (int c = 0; c < C; c++)
                put(r, dr, R(y, x, c), get(a, da, A(y + y0, x + x0, c + c0)) * (double)a->scale);
        } else if (o->op_type == WPK_OP_DEPTH_TO_SPACE) {
            const int bs = (int)o->p0;
            if (aH * bs != H || aW * bs != W || aC != C * bs * bs || o->p1 != 0) abort();
            for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) for (int c = 0; c < C; c++)
                put(r, dr, R(y, x, c), get(a, da, A(y / bs, x / bs, ((y % bs) * bs + x % bs) * C + c)) * (double)a->scale);
        } else if (o->op_type == WPK_OP_PAD_HW) {
            if (aH + (int)(o->p0 + o->p1) != H || aW + (int)(o->p2 + o->p3) != W) abort();
            for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) for (int c = 0; c < C; c++) {
                const int yy = y - (int)o->p0, xx = x - (int)o->p2;
                put(r, dr, R(y, x, c), yy < 0 || xx < 0 || yy >= aH || xx >= aW ? 0 : get(a, da, A(yy, xx, c)) * (double)a->scale);
            }
        } else {
            abort();
        }
    }
    for (uint32_t i = 0; i < h.num_tensors; i++)
        if (i != h.in_tid && i != h.out_tid && T[i].kind != WPK_TK_STATIC_U8 && T[i].kind != WPK_TK_STATIC_S8 && T[i].kind != WPK_TK_STATIC_S32) free(D[i]);
    *out_ms = 5.0;
    q->runs++;
    return 1;
}
