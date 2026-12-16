#pragma once

/*
 * RemoteX: "All displays", every display shown at once in one stream.
 *
 * Two displays sit side by side; three or four fill a 2x2 grid. Every cell is
 * the size of the largest display, and each display sits centred in its cell
 * at full size, so nothing is scaled until the encoder fits the whole frame to
 * the viewer. Pointer positions on the grid map back to one display.
 */

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TR_GRID_ID "grid"
#define TR_GRID_NAME "All displays"
#define TR_GRID_MAX 4

typedef struct {
    char id[64];     /* the display's id, as in the displays list */
    char name[64];
    int width;
    int height;
} tr_grid_src_t;

typedef struct {
    char id[64];
    char name[64];
    int x, y, width, height;            /* the display's picture, in grid pixels */
    int cell_x, cell_y, cell_w, cell_h; /* its cell */
} tr_grid_tile_t;

typedef struct {
    int count;
    int cols;
    int rows;
    int width;     /* the whole grid frame */
    int height;
    tr_grid_tile_t tiles[TR_GRID_MAX];
} tr_grid_layout_t;

bool tr_grid_is_id(const char *id);

/* Lays out up to TR_GRID_MAX displays in order. Returns false for fewer than 2. */
bool tr_grid_layout_make(const tr_grid_src_t *srcs, int n, tr_grid_layout_t *out);

/*
 * The tile under a grid point (nx, ny in 0..1 over the whole frame) and the
 * point's place on that display (0..1). A point in a cell's margin, or outside
 * the frame, lands on the nearest edge of that cell's display. Returns -1 only
 * for an empty layout.
 */
int tr_grid_hit(const tr_grid_layout_t *l, double nx, double ny, double *lx, double *ly);

/* A grid point's place on one tile's display (0..1), clamped to its edges: for drags that leave the tile. */
void tr_grid_to_tile(const tr_grid_layout_t *l, int tile, double nx, double ny, double *lx, double *ly);

/*
 * The grid as it is now: the desktop's monitors (primary first), then the
 * running extra displays. False when there are fewer than two. Backend code.
 */
bool tr_grid_layout_current(tr_grid_layout_t *out);

/* Same tiles in the same places: a running grid can keep going. */
bool tr_grid_layout_equal(const tr_grid_layout_t *a, const tr_grid_layout_t *b);

#ifdef __cplusplus
}
#endif
