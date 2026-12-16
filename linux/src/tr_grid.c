/* RemoteX: the "All displays" grid layout (see tr_grid.h). */
#include "tr_grid.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

bool tr_grid_is_id(const char *id) {
    return id && strcmp(id, TR_GRID_ID) == 0;
}

bool tr_grid_layout_make(const tr_grid_src_t *srcs, int n, tr_grid_layout_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!srcs || n < 2) return false;
    if (n > TR_GRID_MAX) n = TR_GRID_MAX;
    int cell_w = 0, cell_h = 0;
    for (int i = 0; i < n; ++i) {
        if (srcs[i].width <= 0 || srcs[i].height <= 0) return false;
        if (srcs[i].width > cell_w) cell_w = srcs[i].width;
        if (srcs[i].height > cell_h) cell_h = srcs[i].height;
    }
    cell_w = (cell_w + 1) & ~1;   /* even, for the encoder's 4:2:0 */
    cell_h = (cell_h + 1) & ~1;
    out->count = n;
    out->cols = 2;
    out->rows = n == 2 ? 1 : 2;
    out->width = cell_w * out->cols;
    out->height = cell_h * out->rows;
    for (int i = 0; i < n; ++i) {
        tr_grid_tile_t *t = &out->tiles[i];
        snprintf(t->id, sizeof(t->id), "%s", srcs[i].id);
        snprintf(t->name, sizeof(t->name), "%s", srcs[i].name[0] ? srcs[i].name : srcs[i].id);
        t->cell_w = cell_w;
        t->cell_h = cell_h;
        t->cell_x = (i % 2) * cell_w;
        t->cell_y = (i / 2) * cell_h;
        t->width = srcs[i].width;
        t->height = srcs[i].height;
        t->x = t->cell_x + ((cell_w - t->width) / 2 & ~1);
        t->y = t->cell_y + ((cell_h - t->height) / 2 & ~1);
    }
    return true;
}

static double clamp01(double v) {
    if (!isfinite(v) || v < 0.0) return 0.0;
    return v > 1.0 ? 1.0 : v;
}

void tr_grid_to_tile(const tr_grid_layout_t *l, int tile, double nx, double ny, double *lx, double *ly) {
    double x = 0.5, y = 0.5;
    if (l && tile >= 0 && tile < l->count && l->width > 0 && l->height > 0) {
        const tr_grid_tile_t *t = &l->tiles[tile];
        double px = (isfinite(nx) ? nx : 0.0) * (double)l->width;
        double py = (isfinite(ny) ? ny : 0.0) * (double)l->height;
        x = t->width > 1 ? (px - (double)t->x) / (double)(t->width - 1) : 0.0;
        y = t->height > 1 ? (py - (double)t->y) / (double)(t->height - 1) : 0.0;
    }
    if (lx) *lx = clamp01(x);
    if (ly) *ly = clamp01(y);
}

int tr_grid_hit(const tr_grid_layout_t *l, double nx, double ny, double *lx, double *ly) {
    if (!l || l->count <= 0 || l->width <= 0 || l->height <= 0) {
        if (lx) *lx = 0.5;
        if (ly) *ly = 0.5;
        return -1;
    }
    nx = clamp01(nx);
    ny = clamp01(ny);
    int col = (int)(nx * (double)l->cols);
    int row = (int)(ny * (double)l->rows);
    if (col >= l->cols) col = l->cols - 1;
    if (row >= l->rows) row = l->rows - 1;
    int tile = row * l->cols + col;
    if (tile >= l->count) {
        /* The empty fourth cell of a three-display grid: the display above it. */
        tile = col;
    }
    tr_grid_to_tile(l, tile, nx, ny, lx, ly);
    return tile;
}

bool tr_grid_layout_equal(const tr_grid_layout_t *a, const tr_grid_layout_t *b) {
    if (!a || !b || a->count != b->count || a->width != b->width || a->height != b->height) return false;
    for (int i = 0; i < a->count; ++i) {
        const tr_grid_tile_t *p = &a->tiles[i], *q = &b->tiles[i];
        if (strcmp(p->id, q->id) != 0 || p->x != q->x || p->y != q->y || p->width != q->width ||
            p->height != q->height)
            return false;
    }
    return true;
}
