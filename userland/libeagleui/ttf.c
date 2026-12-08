/*
 * EagleOS v0.11.0-11.3 Pure-C Runtime TrueType (.ttf) Outline Rasterizer
 * Supports SFNT head/hhea/maxp/cmap(4 & 12)/loca(short & long)/hmtx/glyf
 * (simple & compound glyphs), quadratic Bezier flattening, 4x4 supersampled
 * non-zero winding anti-aliasing, and an internal LRU glyph bitmap cache.
 */
#include "ttf.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TTF_CACHE_SLOTS 256U
#define TTF_MAX_POINTS  2048U
#define TTF_MAX_EDGES   8192U
#define TTF_SUPERSAMPLE 4

struct ttf_pt {
    float x;
    float y;
    uint8_t on_curve;
};

struct ttf_edge {
    float x0, y0;
    float x1, y1;
    int dir; /* +1 downward, -1 upward */
};

struct ui_ttf_font {
    uint8_t *data;
    size_t size;

    uint32_t off_head;
    uint32_t off_hhea;
    uint32_t off_maxp;
    uint32_t off_cmap;
    uint32_t off_loca;
    uint32_t off_glyf;
    uint32_t off_hmtx;

    uint16_t units_per_em;
    int16_t  index_to_loc_fmt;
    uint16_t num_glyphs;
    uint16_t num_hmetrics;
    int16_t  ascent;
    int16_t  descent;
    int16_t  line_gap;

    uint32_t cmap_sub_off;
    uint16_t cmap_fmt;

    struct ui_ttf_glyph cache[TTF_CACHE_SLOTS];
    uint64_t cache_tick[TTF_CACHE_SLOTS];
    uint64_t tick_counter;
};

static inline uint16_t rd_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline int16_t rd_be16s(const uint8_t *p)
{
    return (int16_t)rd_be16(p);
}

static inline uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static uint32_t find_table(const uint8_t *data, size_t size, const char tag[4])
{
    if (size < 12U) { return 0U; }
    uint16_t num_tables = rd_be16(data + 4);
    if (12U + (size_t)num_tables * 16U > size) { return 0U; }
    for (uint16_t i = 0U; i < num_tables; i++) {
        const uint8_t *rec = data + 12U + (size_t)i * 16U;
        if (memcmp(rec, tag, 4U) == 0) {
            uint32_t off = rd_be32(rec + 8);
            uint32_t len = rd_be32(rec + 12);
            if (off < size && (size_t)off + (size_t)len <= size) {
                return off;
            }
        }
    }
    return 0U;
}

static void find_best_cmap(struct ui_ttf_font *f)
{
    f->cmap_sub_off = 0U;
    f->cmap_fmt = 0U;
    if (f->off_cmap == 0U || f->off_cmap + 4U > f->size) { return; }

    uint16_t num_sub = rd_be16(f->data + f->off_cmap + 2U);
    if (f->off_cmap + 4U + (size_t)num_sub * 8U > f->size) { return; }

    int best_score = -1;
    for (uint16_t i = 0U; i < num_sub; i++) {
        const uint8_t *rec = f->data + f->off_cmap + 4U + (size_t)i * 8U;
        uint16_t pid = rd_be16(rec);
        uint16_t eid = rd_be16(rec + 2);
        uint32_t rel = rd_be32(rec + 4);
        if (f->off_cmap + rel + 4U > f->size) { continue; }
        uint16_t fmt = rd_be16(f->data + f->off_cmap + rel);
        if (fmt != 4U && fmt != 12U) { continue; }

        int score = 0;
        if (pid == 3U && eid == 10U && fmt == 12U) { score = 100; }
        else if (pid == 0U && fmt == 12U)          { score = 90; }
        else if (pid == 3U && eid == 1U && fmt == 4U) { score = 80; }
        else if (pid == 0U && fmt == 4U)           { score = 70; }
        else                                       { score = 10; }

        if (score > best_score) {
            best_score = score;
            f->cmap_sub_off = f->off_cmap + rel;
            f->cmap_fmt = fmt;
        }
    }
}

static uint16_t map_codepoint(const struct ui_ttf_font *f, uint32_t cp)
{
    if (f->cmap_sub_off == 0U) { return 0U; }
    const uint8_t *sub = f->data + f->cmap_sub_off;
    size_t avail = f->size - f->cmap_sub_off;

    if (f->cmap_fmt == 12U && avail >= 16U) {
        uint32_t ngroups = rd_be32(sub + 12U);
        if (16U + (size_t)ngroups * 12U > avail) { return 0U; }
        uint32_t lo = 0U, hi = ngroups;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2U;
            const uint8_t *g = sub + 16U + (size_t)mid * 12U;
            uint32_t start = rd_be32(g);
            uint32_t end = rd_be32(g + 4U);
            if (cp < start) { hi = mid; }
            else if (cp > end) { lo = mid + 1U; }
            else {
                uint32_t gid = rd_be32(g + 8U) + (cp - start);
                return (gid < f->num_glyphs) ? (uint16_t)gid : 0U;
            }
        }
        return 0U;
    }

    if (f->cmap_fmt == 4U && avail >= 16U && cp <= 0xFFFFU) {
        uint16_t seg_x2 = rd_be16(sub + 6U);
        uint16_t seg_cnt = seg_x2 / 2U;
        size_t end_off = 14U;
        size_t start_off = end_off + (size_t)seg_x2 + 2U;
        size_t delta_off = start_off + (size_t)seg_x2;
        size_t range_off = delta_off + (size_t)seg_x2;
        if (range_off + (size_t)seg_x2 > avail) { return 0U; }

        uint16_t c16 = (uint16_t)cp;
        for (uint16_t i = 0U; i < seg_cnt; i++) {
            uint16_t end_c = rd_be16(sub + end_off + (size_t)i * 2U);
            if (c16 > end_c) { continue; }
            uint16_t start_c = rd_be16(sub + start_off + (size_t)i * 2U);
            if (c16 < start_c) { return 0U; }
            int16_t delta = rd_be16s(sub + delta_off + (size_t)i * 2U);
            uint16_t roff = rd_be16(sub + range_off + (size_t)i * 2U);
            if (roff == 0U) {
                return (uint16_t)(c16 + (uint16_t)delta);
            }
            size_t gid_pos = range_off + (size_t)i * 2U + (size_t)roff + (size_t)(c16 - start_c) * 2U;
            if (gid_pos + 2U > avail) { return 0U; }
            uint16_t gid = rd_be16(sub + gid_pos);
            if (gid == 0U) { return 0U; }
            return (uint16_t)(gid + (uint16_t)delta);
        }
    }
    return 0U;
}

static bool get_glyph_span(const struct ui_ttf_font *f, uint16_t gid,
                           uint32_t *off_out, uint32_t *len_out)
{
    if (gid >= f->num_glyphs || f->off_loca == 0U || f->off_glyf == 0U) { return false; }
    uint32_t o0 = 0U, o1 = 0U;
    if (f->index_to_loc_fmt == 0) {
        size_t pos = (size_t)f->off_loca + (size_t)gid * 2U;
        if (pos + 4U > f->size) { return false; }
        o0 = (uint32_t)rd_be16(f->data + pos) * 2U;
        o1 = (uint32_t)rd_be16(f->data + pos + 2U) * 2U;
    } else {
        size_t pos = (size_t)f->off_loca + (size_t)gid * 4U;
        if (pos + 8U > f->size) { return false; }
        o0 = rd_be32(f->data + pos);
        o1 = rd_be32(f->data + pos + 4U);
    }
    if (o1 < o0 || (size_t)f->off_glyf + (size_t)o1 > f->size) { return false; }
    *off_out = f->off_glyf + o0;
    *len_out = o1 - o0;
    return true;
}

static void get_hmetrics(const struct ui_ttf_font *f, uint16_t gid,
                         uint16_t *adv_out, int16_t *lsb_out)
{
    *adv_out = (uint16_t)(f->units_per_em / 2U);
    *lsb_out = 0;
    if (f->off_hmtx == 0U || f->num_hmetrics == 0U) { return; }
    if (gid < f->num_hmetrics) {
        size_t pos = (size_t)f->off_hmtx + (size_t)gid * 4U;
        if (pos + 4U <= f->size) {
            *adv_out = rd_be16(f->data + pos);
            *lsb_out = rd_be16s(f->data + pos + 2U);
        }
    } else {
        size_t last = (size_t)f->off_hmtx + (size_t)(f->num_hmetrics - 1U) * 4U;
        if (last + 2U <= f->size) { *adv_out = rd_be16(f->data + last); }
        size_t lpos = (size_t)f->off_hmtx + (size_t)f->num_hmetrics * 4U +
                      (size_t)(gid - f->num_hmetrics) * 2U;
        if (lpos + 2U <= f->size) { *lsb_out = rd_be16s(f->data + lpos); }
    }
}

struct edge_list {
    struct ttf_edge *items;
    size_t count;
    size_t cap;
};

static void add_line_edge(struct edge_list *el, float x0, float y0, float x1, float y1)
{
    if (el->count >= el->cap || fabsf(y1 - y0) < 1e-5f) { return; }
    struct ttf_edge *e = &el->items[el->count++];
    if (y0 < y1) {
        e->x0 = x0; e->y0 = y0; e->x1 = x1; e->y1 = y1; e->dir = 1;
    } else {
        e->x0 = x1; e->y0 = y1; e->x1 = x0; e->y1 = y0; e->dir = -1;
    }
}

static void add_quad_bezier(struct edge_list *el,
                            float x0, float y0, float cx, float cy, float x1, float y1)
{
    /* Adaptive chord flatness check (pixel-space error <= 0.15 px) */
    float mx = 0.5f * (x0 + x1);
    float my = 0.5f * (y0 + y1);
    float dx = cx - mx;
    float dy = cy - my;
    float dist = sqrtf(dx * dx + dy * dy);
    int steps = (int)ceilf(sqrtf(dist * 4.0f));
    if (steps < 2) { steps = 2; }
    if (steps > 24) { steps = 24; }

    float px = x0, py = y0;
    for (int i = 1; i <= steps; i++) {
        float t = (float)i / (float)steps;
        float mt = 1.0f - t;
        float nx = mt * mt * x0 + 2.0f * mt * t * cx + t * t * x1;
        float ny = mt * mt * y0 + 2.0f * mt * t * cy + t * t * y1;
        add_line_edge(el, px, py, nx, ny);
        px = nx; py = ny;
    }
}

static void emit_contour_edges(struct edge_list *el, const struct ttf_pt *pts, size_t n)
{
    if (n < 2U) { return; }
    /* Find a guaranteed on-curve starting point */
    float sx, sy;
    size_t start_i = 0U;
    bool has_on = false;
    for (size_t i = 0U; i < n; i++) {
        if (pts[i].on_curve) {
            sx = pts[i].x; sy = pts[i].y;
            start_i = i;
            has_on = true;
            break;
        }
    }
    if (!has_on) {
        sx = 0.5f * (pts[n - 1U].x + pts[0].x);
        sy = 0.5f * (pts[n - 1U].y + pts[0].y);
        start_i = 0U;
    }

    float cur_x = sx, cur_y = sy;
    size_t idx = has_on ? ((start_i + 1U) % n) : 0U;
    size_t steps = has_on ? n : (n + 1U);

    for (size_t s = 0U; s < steps; ) {
        if (has_on && s == steps - 1U) {
            add_line_edge(el, cur_x, cur_y, sx, sy);
            break;
        }
        const struct ttf_pt *p = &pts[idx];
        if (p->on_curve) {
            add_line_edge(el, cur_x, cur_y, p->x, p->y);
            cur_x = p->x; cur_y = p->y;
            idx = (idx + 1U) % n;
            s++;
        } else {
            size_t next_idx = (idx + 1U) % n;
            const struct ttf_pt *q = &pts[next_idx];
            if (q->on_curve) {
                add_quad_bezier(el, cur_x, cur_y, p->x, p->y, q->x, q->y);
                cur_x = q->x; cur_y = q->y;
                idx = (next_idx + 1U) % n;
                s += 2U;
            } else {
                float mid_x = 0.5f * (p->x + q->x);
                float mid_y = 0.5f * (p->y + q->y);
                add_quad_bezier(el, cur_x, cur_y, p->x, p->y, mid_x, mid_y);
                cur_x = mid_x; cur_y = mid_y;
                idx = next_idx;
                s += 1U;
            }
        }
    }
}

static void collect_glyph_edges(const struct ui_ttf_font *f, uint16_t gid,
                                float scale, float m00, float m01, float m10, float m11,
                                float tx, float ty, int depth, struct edge_list *el)
{
    if (depth > 8) { return; }
    uint32_t goff = 0U, glen = 0U;
    if (!get_glyph_span(f, gid, &goff, &glen) || glen < 10U) { return; }

    const uint8_t *g = f->data + goff;
    int16_t num_contours = rd_be16s(g);

    if (num_contours > 0) {
        size_t nc = (size_t)num_contours;
        if (10U + nc * 2U + 2U > glen) { return; }

        uint16_t last_pt = rd_be16(g + 10U + (nc - 1U) * 2U);
        size_t npts = (size_t)last_pt + 1U;
        if (npts > TTF_MAX_POINTS) { return; }

        uint16_t instr_len = rd_be16(g + 10U + nc * 2U);
        size_t pos = 10U + nc * 2U + 2U + (size_t)instr_len;
        if (pos >= glen) { return; }

        uint8_t *flags = (uint8_t *)malloc(npts);
        struct ttf_pt *pts = (struct ttf_pt *)malloc(npts * sizeof(struct ttf_pt));
        if (!flags || !pts) { free(flags); free(pts); return; }

        /* Decode flags with repeat compression */
        for (size_t i = 0U; i < npts; ) {
            if (pos >= glen) { free(flags); free(pts); return; }
            uint8_t fl = g[pos++];
            flags[i++] = fl;
            if ((fl & 0x08U) != 0U) {
                if (pos >= glen) { free(flags); free(pts); return; }
                uint8_t rep = g[pos++];
                while (rep-- > 0U && i < npts) { flags[i++] = fl; }
            }
        }

        /* Decode X coordinates */
        int32_t x = 0;
        for (size_t i = 0U; i < npts; i++) {
            uint8_t fl = flags[i];
            if ((fl & 0x02U) != 0U) {
                if (pos >= glen) { free(flags); free(pts); return; }
                int32_t dx = (int32_t)g[pos++];
                x += ((fl & 0x10U) != 0U) ? dx : -dx;
            } else if ((fl & 0x10U) == 0U) {
                if (pos + 2U > glen) { free(flags); free(pts); return; }
                x += (int32_t)rd_be16s(g + pos);
                pos += 2U;
            }
            pts[i].x = (float)x;
            pts[i].on_curve = (fl & 0x01U);
        }

        /* Decode Y coordinates */
        int32_t y = 0;
        for (size_t i = 0U; i < npts; i++) {
            uint8_t fl = flags[i];
            if ((fl & 0x04U) != 0U) {
                if (pos >= glen) { free(flags); free(pts); return; }
                int32_t dy = (int32_t)g[pos++];
                y += ((fl & 0x20U) != 0U) ? dy : -dy;
            } else if ((fl & 0x20U) == 0U) {
                if (pos + 2U > glen) { free(flags); free(pts); return; }
                y += (int32_t)rd_be16s(g + pos);
                pos += 2U;
            }
            /* Transform into pixel space with Y inverted (+down) */
            float fx = pts[i].x;
            float fy = (float)y;
            float rx = m00 * fx + m01 * fy + tx;
            float ry = m10 * fx + m11 * fy + ty;
            pts[i].x = rx * scale;
            pts[i].y = -ry * scale;
        }

        size_t cstart = 0U;
        for (size_t c = 0U; c < nc; c++) {
            size_t cend = (size_t)rd_be16(g + 10U + c * 2U);
            if (cend >= cstart && cend < npts) {
                emit_contour_edges(el, &pts[cstart], cend - cstart + 1U);
            }
            cstart = cend + 1U;
        }

        free(flags);
        free(pts);
    } else if (num_contours < 0) {
        /* Compound glyph */
        size_t pos = 10U;
        for (;;) {
            if (pos + 4U > glen) { break; }
            uint16_t flags = rd_be16(g + pos);
            uint16_t sub_gid = rd_be16(g + pos + 2U);
            pos += 4U;

            float dx = 0.0f, dy = 0.0f;
            if ((flags & 0x0001U) != 0U) { /* ARG_1_AND_2_ARE_WORDS */
                if (pos + 4U > glen) { break; }
                if ((flags & 0x0002U) != 0U) {
                    dx = (float)rd_be16s(g + pos);
                    dy = (float)rd_be16s(g + pos + 2U);
                }
                pos += 4U;
            } else {
                if (pos + 2U > glen) { break; }
                if ((flags & 0x0002U) != 0U) {
                    dx = (float)(int8_t)g[pos];
                    dy = (float)(int8_t)g[pos + 1U];
                }
                pos += 2U;
            }

            float a = 1.0f, b = 0.0f, c = 0.0f, d = 1.0f;
            if ((flags & 0x0008U) != 0U) { /* WE_HAVE_A_SCALE */
                if (pos + 2U > glen) { break; }
                a = d = (float)rd_be16s(g + pos) / 16384.0f;
                pos += 2U;
            } else if ((flags & 0x0040U) != 0U) { /* WE_HAVE_AN_X_AND_Y_SCALE */
                if (pos + 4U > glen) { break; }
                a = (float)rd_be16s(g + pos) / 16384.0f;
                d = (float)rd_be16s(g + pos + 2U) / 16384.0f;
                pos += 4U;
            } else if ((flags & 0x0080U) != 0U) { /* WE_HAVE_A_TWO_BY_TWO */
                if (pos + 8U > glen) { break; }
                a = (float)rd_be16s(g + pos) / 16384.0f;
                b = (float)rd_be16s(g + pos + 2U) / 16384.0f;
                c = (float)rd_be16s(g + pos + 4U) / 16384.0f;
                d = (float)rd_be16s(g + pos + 6U) / 16384.0f;
                pos += 8U;
            }

            float nm00 = m00 * a + m01 * c;
            float nm01 = m00 * b + m01 * d;
            float nm10 = m10 * a + m11 * c;
            float nm11 = m10 * b + m11 * d;
            float ntx = m00 * dx + m01 * dy + tx;
            float nty = m10 * dx + m11 * dy + ty;
            collect_glyph_edges(f, sub_gid, scale, nm00, nm01, nm10, nm11, ntx, nty, depth + 1, el);

            if ((flags & 0x0020U) == 0U) { break; } /* MORE_COMPONENTS */
        }
    }
}

static void rasterize_edges(const struct edge_list *el, int x0, int y0, int w, int h, uint8_t *alpha)
{
    memset(alpha, 0, (size_t)w * (size_t)h);
    if (el->count == 0U || w <= 0 || h <= 0) { return; }

    /* Non-zero winding rule at 4x4 subpixel grid (16 samples per pixel) */
    float xs[256];
    int dirs[256];

    for (int py = 0; py < h; py++) {
        uint8_t *row_out = &alpha[(size_t)py * (size_t)w];
        uint16_t cov[256];
        if (w > 256) { continue; }
        memset(cov, 0, (size_t)w * sizeof(uint16_t));

        for (int sy = 0; sy < TTF_SUPERSAMPLE; sy++) {
            float sample_y = (float)(y0 + py) + ((float)sy + 0.5f) / (float)TTF_SUPERSAMPLE;
            size_t nx = 0U;

            for (size_t i = 0U; i < el->count && nx < 256U; i++) {
                const struct ttf_edge *e = &el->items[i];
                if (sample_y >= e->y0 && sample_y < e->y1) {
                    float t = (sample_y - e->y0) / (e->y1 - e->y0);
                    xs[nx] = e->x0 + t * (e->x1 - e->x0);
                    dirs[nx] = e->dir;
                    nx++;
                }
            }
            if (nx < 2U) { continue; }

            /* Insertion sort intersections by X */
            for (size_t i = 1U; i < nx; i++) {
                float kx = xs[i];
                int kd = dirs[i];
                size_t j = i;
                while (j > 0U && xs[j - 1U] > kx) {
                    xs[j] = xs[j - 1U];
                    dirs[j] = dirs[j - 1U];
                    j--;
                }
                xs[j] = kx;
                dirs[j] = kd;
            }

            /* Accumulate 4 horizontal subsamples per pixel using non-zero winding */
            int wind = 0;
            size_t ei = 0U;
            for (int px = 0; px < w; px++) {
                float base_x = (float)(x0 + px);
                for (int sx = 0; sx < TTF_SUPERSAMPLE; sx++) {
                    float sample_x = base_x + ((float)sx + 0.5f) / (float)TTF_SUPERSAMPLE;
                    while (ei < nx && xs[ei] <= sample_x) {
                        wind += dirs[ei];
                        ei++;
                    }
                    if (wind != 0) {
                        cov[px]++;
                    }
                }
            }
        }

        for (int px = 0; px < w; px++) {
            uint32_t c = (uint32_t)cov[px] * 255U / (uint32_t)(TTF_SUPERSAMPLE * TTF_SUPERSAMPLE);
            if (c > 255U) { c = 255U; }
            row_out[px] = (uint8_t)c;
        }
    }
}

struct ui_ttf_font *ui_ttf_open(const char *path)
{
    if (!path) { return NULL; }
    FILE *fp = fopen(path, "rb");
    if (!fp) { return NULL; }
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    long sz = ftell(fp);
    if (sz <= 64 || sz > 8L * 1024L * 1024L) { fclose(fp); return NULL; }
    rewind(fp);

    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(fp); return NULL; }
    if (fread(buf, 1U, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    fclose(fp);

    struct ui_ttf_font *f = (struct ui_ttf_font *)calloc(1U, sizeof(*f));
    if (!f) { free(buf); return NULL; }
    f->data = buf;
    f->size = (size_t)sz;

    f->off_head = find_table(buf, f->size, "head");
    f->off_hhea = find_table(buf, f->size, "hhea");
    f->off_maxp = find_table(buf, f->size, "maxp");
    f->off_cmap = find_table(buf, f->size, "cmap");
    f->off_loca = find_table(buf, f->size, "loca");
    f->off_glyf = find_table(buf, f->size, "glyf");
    f->off_hmtx = find_table(buf, f->size, "hmtx");

    if (f->off_head == 0U || f->off_hhea == 0U || f->off_maxp == 0U ||
        f->off_cmap == 0U || f->off_loca == 0U || f->off_glyf == 0U ||
        f->off_head + 54U > f->size || f->off_hhea + 36U > f->size ||
        f->off_maxp + 6U > f->size) {
        free(buf);
        free(f);
        return NULL;
    }

    f->units_per_em = rd_be16(buf + f->off_head + 18U);
    f->index_to_loc_fmt = rd_be16s(buf + f->off_head + 50U);
    f->ascent = rd_be16s(buf + f->off_hhea + 4U);
    f->descent = rd_be16s(buf + f->off_hhea + 6U);
    f->line_gap = rd_be16s(buf + f->off_hhea + 8U);
    f->num_hmetrics = rd_be16(buf + f->off_hhea + 34U);
    f->num_glyphs = rd_be16(buf + f->off_maxp + 4U);

    if (f->units_per_em == 0U || f->num_glyphs == 0U) {
        free(buf);
        free(f);
        return NULL;
    }

    find_best_cmap(f);
    if (f->cmap_sub_off == 0U) {
        free(buf);
        free(f);
        return NULL;
    }
    return f;
}

void ui_ttf_close(struct ui_ttf_font *font)
{
    if (!font) { return; }
    for (size_t i = 0U; i < TTF_CACHE_SLOTS; i++) {
        free(font->cache[i].alpha);
    }
    free(font->data);
    free(font);
}

void ui_ttf_metrics(const struct ui_ttf_font *font, int px_size,
                    int *ascent_out, int *descent_out, int *line_height_out)
{
    if (!font || px_size <= 0) { return; }
    float scale = (float)px_size / (float)font->units_per_em;
    int asc = (int)ceilf((float)font->ascent * scale);
    int desc = (int)floorf((float)font->descent * scale); /* negative */
    int gap = (int)ceilf((float)font->line_gap * scale);
    if (ascent_out)      { *ascent_out = asc; }
    if (descent_out)     { *descent_out = desc; }
    if (line_height_out) { *line_height_out = asc - desc + gap; }
}

const struct ui_ttf_glyph *ui_ttf_get_glyph(struct ui_ttf_font *font, uint32_t codepoint, int px_size)
{
    if (!font || px_size < 6 || px_size > 96) { return NULL; }

    /* Cache hit? */
    size_t lru = 0U;
    uint64_t oldest = UINT64_MAX;
    for (size_t i = 0U; i < TTF_CACHE_SLOTS; i++) {
        if (font->cache_tick[i] != 0ULL &&
            font->cache[i].codepoint == codepoint &&
            font->cache[i].px_size == px_size) {
            font->cache_tick[i] = ++font->tick_counter;
            return &font->cache[i];
        }
        if (font->cache_tick[i] < oldest) {
            oldest = font->cache_tick[i];
            lru = i;
        }
    }

    uint16_t gid = map_codepoint(font, codepoint);
    float scale = (float)px_size / (float)font->units_per_em;
    uint16_t adv_fu = 0U;
    int16_t lsb_fu = 0;
    get_hmetrics(font, gid, &adv_fu, &lsb_fu);

    struct edge_list el;
    el.items = (struct ttf_edge *)malloc(TTF_MAX_EDGES * sizeof(struct ttf_edge));
    el.count = 0U;
    el.cap = TTF_MAX_EDGES;
    if (!el.items) { return NULL; }

    collect_glyph_edges(font, gid, scale, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0, &el);

    struct ui_ttf_glyph *slot = &font->cache[lru];
    free(slot->alpha);
    memset(slot, 0, sizeof(*slot));
    slot->codepoint = codepoint;
    slot->px_size = px_size;
    slot->advance = (int)roundf((float)adv_fu * scale);
    if (slot->advance < 1) { slot->advance = 1; }

    if (el.count > 0U) {
        float min_x = 1e9f, max_x = -1e9f, min_y = 1e9f, max_y = -1e9f;
        for (size_t i = 0U; i < el.count; i++) {
            if (el.items[i].x0 < min_x) { min_x = el.items[i].x0; }
            if (el.items[i].x1 < min_x) { min_x = el.items[i].x1; }
            if (el.items[i].x0 > max_x) { max_x = el.items[i].x0; }
            if (el.items[i].x1 > max_x) { max_x = el.items[i].x1; }
            if (el.items[i].y0 < min_y) { min_y = el.items[i].y0; }
            if (el.items[i].y1 < min_y) { min_y = el.items[i].y1; }
            if (el.items[i].y0 > max_y) { max_y = el.items[i].y0; }
            if (el.items[i].y1 > max_y) { max_y = el.items[i].y1; }
        }
        int ix0 = (int)floorf(min_x);
        int iy0 = (int)floorf(min_y);
        int ix1 = (int)ceilf(max_x);
        int iy1 = (int)ceilf(max_y);
        int gw = ix1 - ix0;
        int gh = iy1 - iy0;
        if (gw > 0 && gh > 0 && gw <= 256 && gh <= 256) {
            uint8_t *alpha = (uint8_t *)malloc((size_t)gw * (size_t)gh);
            if (alpha) {
                rasterize_edges(&el, ix0, iy0, gw, gh, alpha);
                slot->width = gw;
                slot->height = gh;
                slot->bearing_x = ix0;
                slot->bearing_y = -iy0; /* pixels above baseline */
                slot->alpha = alpha;
            }
        }
    }

    free(el.items);
    font->cache_tick[lru] = ++font->tick_counter;
    return slot;
}
