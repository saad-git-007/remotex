/* RemoteX: tests for the "All displays" grid layout and pointer mapping. */
#include "tr_grid.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_checks = 0, g_failed = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        g_checks++;                                                       \
        if (!(cond)) {                                                    \
            g_failed++;                                                   \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                 \
    } while (0)

static bool near(double a, double b) {
    return fabs(a - b) < 1e-6;
}

static tr_grid_src_t src(const char *id, int w, int h) {
    tr_grid_src_t s;
    memset(&s, 0, sizeof(s));
    snprintf(s.id, sizeof(s.id), "%s", id);
    snprintf(s.name, sizeof(s.name), "Name %s", id);
    s.width = w;
    s.height = h;
    return s;
}

static void test_shapes(void) {
    tr_grid_src_t s[5] = {src("default", 1920, 1080), src("virtual-2", 1920, 1080), src("virtual-3", 1920, 1080),
                          src("virtual-4", 1920, 1080), src("virtual-5", 1920, 1080)};
    tr_grid_layout_t l;
    CHECK(!tr_grid_layout_make(s, 0, &l));
    CHECK(!tr_grid_layout_make(s, 1, &l));
    CHECK(l.count == 0);
    CHECK(!tr_grid_layout_make(NULL, 2, &l));

    /* Two: side by side. */
    CHECK(tr_grid_layout_make(s, 2, &l));
    CHECK(l.count == 2 && l.cols == 2 && l.rows == 1);
    CHECK(l.width == 3840 && l.height == 1080);
    CHECK(l.tiles[0].x == 0 && l.tiles[0].y == 0 && l.tiles[1].x == 1920 && l.tiles[1].y == 0);
    CHECK(strcmp(l.tiles[1].id, "virtual-2") == 0 && strcmp(l.tiles[1].name, "Name virtual-2") == 0);

    /* Three: 2x2 with the bottom right cell empty. */
    CHECK(tr_grid_layout_make(s, 3, &l));
    CHECK(l.count == 3 && l.cols == 2 && l.rows == 2 && l.width == 3840 && l.height == 2160);
    CHECK(l.tiles[2].x == 0 && l.tiles[2].y == 1080);

    /* Four: 2x2, in reading order. */
    CHECK(tr_grid_layout_make(s, 4, &l));
    CHECK(l.count == 4 && l.tiles[3].x == 1920 && l.tiles[3].y == 1080);
    CHECK(l.tiles[3].cell_w == 1920 && l.tiles[3].cell_h == 1080);

    /* Never more than four. */
    CHECK(tr_grid_layout_make(s, 5, &l));
    CHECK(l.count == 4);

    /* A display with no size is refused. */
    tr_grid_src_t bad[2] = {src("a", 1920, 1080), src("b", 0, 1080)};
    CHECK(!tr_grid_layout_make(bad, 2, &l));
}

static void test_mixed_sizes(void) {
    /* Cells take the largest size; smaller pictures sit centred on even pixels. */
    tr_grid_src_t s[3] = {src("default", 1920, 1080), src("virtual-2", 1280, 720), src("virtual-3", 1365, 767)};
    tr_grid_layout_t l;
    CHECK(tr_grid_layout_make(s, 3, &l));
    CHECK(l.width == 3840 && l.height == 2160);
    CHECK(l.tiles[1].x == 1920 + 320 && l.tiles[1].y == 180);
    CHECK(l.tiles[1].width == 1280 && l.tiles[1].height == 720);
    CHECK(l.tiles[2].x % 2 == 0 && l.tiles[2].y % 2 == 0);
    CHECK(l.tiles[2].x >= l.tiles[2].cell_x && l.tiles[2].x + l.tiles[2].width <= l.tiles[2].cell_x + l.tiles[2].cell_w);
    CHECK(l.tiles[2].y >= l.tiles[2].cell_y && l.tiles[2].y + l.tiles[2].height <= l.tiles[2].cell_y + l.tiles[2].cell_h);

    /* Odd sizes give even cells. */
    tr_grid_src_t odd[2] = {src("a", 1001, 701), src("b", 800, 600)};
    CHECK(tr_grid_layout_make(odd, 2, &l));
    CHECK(l.width == 2004 && l.height == 702);
}

static void test_hit(void) {
    tr_grid_src_t s[4] = {src("default", 1920, 1080), src("virtual-2", 1920, 1080), src("virtual-3", 1920, 1080),
                          src("virtual-4", 1920, 1080)};
    tr_grid_layout_t l;
    double x = -1, y = -1;
    CHECK(tr_grid_hit(NULL, 0.5, 0.5, &x, &y) == -1 && near(x, 0.5));

    CHECK(tr_grid_layout_make(s, 4, &l));
    CHECK(tr_grid_hit(&l, 0.0, 0.0, &x, &y) == 0 && near(x, 0.0) && near(y, 0.0));
    CHECK(tr_grid_hit(&l, 0.25, 0.25, &x, &y) == 0);
    CHECK(fabs(x - 0.5) < 0.001 && fabs(y - 0.5) < 0.001);
    CHECK(tr_grid_hit(&l, 0.75, 0.25, &x, &y) == 1);
    CHECK(tr_grid_hit(&l, 0.25, 0.75, &x, &y) == 2);
    CHECK(tr_grid_hit(&l, 0.75, 0.75, &x, &y) == 3);
    CHECK(tr_grid_hit(&l, 1.0, 1.0, &x, &y) == 3 && near(x, 1.0) && near(y, 1.0));
    /* The last pixel of the first display, and the first of the second. */
    CHECK(tr_grid_hit(&l, 1919.0 / 3840.0, 0.0, &x, &y) == 0 && near(x, 1.0));
    CHECK(tr_grid_hit(&l, 1920.0 / 3840.0, 0.0, &x, &y) == 1 && near(x, 0.0));
    /* Out of range and junk clamp. */
    CHECK(tr_grid_hit(&l, -3.0, 9.0, &x, &y) == 2 && near(x, 0.0) && near(y, 1.0));
    CHECK(tr_grid_hit(&l, NAN, INFINITY, &x, &y) == 0 && near(x, 0.0) && near(y, 0.0));

    /* Three displays: the empty cell belongs to the display above it. */
    CHECK(tr_grid_layout_make(s, 3, &l));
    CHECK(tr_grid_hit(&l, 0.75, 0.75, &x, &y) == 1 && near(y, 1.0));

    /* Margins land on the display's nearest edge. */
    tr_grid_src_t m[2] = {src("default", 1920, 1080), src("virtual-2", 1280, 720)};
    CHECK(tr_grid_layout_make(m, 2, &l));
    CHECK(tr_grid_hit(&l, 1930.0 / 3840.0, 10.0 / 1080.0, &x, &y) == 1 && near(x, 0.0) && near(y, 0.0));
    CHECK(tr_grid_hit(&l, 0.75, 0.5, &x, &y) == 1 && fabs(x - 0.5) < 0.001 && fabs(y - 0.5) < 0.002);
}

static void test_to_tile(void) {
    tr_grid_src_t s[2] = {src("default", 1920, 1080), src("virtual-2", 1920, 1080)};
    tr_grid_layout_t l;
    double x, y;
    CHECK(tr_grid_layout_make(s, 2, &l));
    /* A drag that started on the left display and moved onto the right one stays at the left's edge. */
    tr_grid_to_tile(&l, 0, 0.9, 0.5, &x, &y);
    CHECK(near(x, 1.0) && fabs(y - 0.5) < 0.001);
    tr_grid_to_tile(&l, 1, 0.1, 0.5, &x, &y);
    CHECK(near(x, 0.0));
    tr_grid_to_tile(&l, 7, 0.1, 0.5, &x, &y);
    CHECK(near(x, 0.5) && near(y, 0.5));
    tr_grid_to_tile(NULL, 0, 0.1, 0.5, &x, &y);
    CHECK(near(x, 0.5));
}

static void test_equal(void) {
    tr_grid_src_t s[3] = {src("default", 1920, 1080), src("virtual-2", 1920, 1080), src("virtual-3", 1920, 1080)};
    tr_grid_layout_t a, b;
    CHECK(tr_grid_layout_make(s, 3, &a));
    CHECK(tr_grid_layout_make(s, 3, &b));
    CHECK(tr_grid_layout_equal(&a, &b));
    CHECK(tr_grid_layout_make(s, 2, &b));
    CHECK(!tr_grid_layout_equal(&a, &b));
    snprintf(s[2].id, sizeof(s[2].id), "virtual-4");
    CHECK(tr_grid_layout_make(s, 3, &b));
    CHECK(!tr_grid_layout_equal(&a, &b));
    CHECK(!tr_grid_layout_equal(&a, NULL));
    CHECK(tr_grid_is_id("grid") && !tr_grid_is_id("Grid") && !tr_grid_is_id(NULL) && !tr_grid_is_id(""));
}

int main(void) {
    test_shapes();
    test_mixed_sizes();
    test_hit();
    test_to_tile();
    test_equal();
    printf("test_grid: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
