#include "../src/tr_window_layout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            exit(1);                                                                     \
        }                                                                                \
    } while (0)

static bool rect_eq(tr_wrect_t r, int x, int y, int w, int h) {
    return r.x == x && r.y == y && r.w == w && r.h == h;
}

static long area(tr_wrect_t r) {
    return (long)r.w * r.h;
}

static bool overlap(tr_wrect_t a, tr_wrect_t b) {
    return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

static void check_tiles(tr_wrect_t work) {
    /* Four quarters, or two halves, cover the work area exactly and never overlap. */
    const tr_zone_t quarters[] = {TR_ZONE_TOP_LEFT, TR_ZONE_TOP_RIGHT, TR_ZONE_BOTTOM_LEFT,
                                  TR_ZONE_BOTTOM_RIGHT};
    long sum = 0;
    for (int i = 0; i < 4; ++i) {
        tr_wrect_t q = tr_zone_rect(work, quarters[i]);
        CHECK(q.w > 0 && q.h > 0);
        CHECK(q.x >= work.x && q.y >= work.y);
        CHECK(q.x + q.w <= work.x + work.w && q.y + q.h <= work.y + work.h);
        sum += area(q);
        for (int j = 0; j < i; ++j) CHECK(!overlap(q, tr_zone_rect(work, quarters[j])));
        /* Each quarter is recognised as itself (when quarters are far bigger than the tolerance). */
        if (work.w > 256 && work.h > 256) CHECK(tr_zone_detect(work, q, false, 32) == quarters[i]);
    }
    CHECK(sum == area(work));

    tr_wrect_t l = tr_zone_rect(work, TR_ZONE_LEFT), r = tr_zone_rect(work, TR_ZONE_RIGHT);
    CHECK(area(l) + area(r) == area(work) && !overlap(l, r) && l.x + l.w == r.x);
    tr_wrect_t t = tr_zone_rect(work, TR_ZONE_TOP), b = tr_zone_rect(work, TR_ZONE_BOTTOM);
    CHECK(area(t) + area(b) == area(work) && !overlap(t, b) && t.y + t.h == b.y);
    if (work.w <= 256 || work.h <= 256) return;
    CHECK(tr_zone_detect(work, l, false, 32) == TR_ZONE_LEFT);
    CHECK(tr_zone_detect(work, r, false, 32) == TR_ZONE_RIGHT);
    CHECK(tr_zone_detect(work, t, false, 32) == TR_ZONE_TOP);
    CHECK(tr_zone_detect(work, b, false, 32) == TR_ZONE_BOTTOM);
    CHECK(tr_zone_detect(work, work, false, 32) == TR_ZONE_FULL);
}

static void check_names(void) {
    const char *names[] = {"full", "left", "right", "top", "bottom", "top-left", "top-right",
                           "bottom-left", "bottom-right", "rect"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        tr_zone_t z = tr_zone_parse(names[i]);
        CHECK(z != TR_ZONE_INVALID);
        CHECK(strcmp(tr_zone_name(z), names[i]) == 0);
    }
    CHECK(tr_zone_parse(NULL) == TR_ZONE_INVALID);
    CHECK(tr_zone_parse("") == TR_ZONE_INVALID);
    CHECK(tr_zone_parse("Top-Left") == TR_ZONE_INVALID);
    CHECK(tr_zone_parse("top-left ") == TR_ZONE_INVALID);
    CHECK(tr_zone_name(TR_ZONE_INVALID) == NULL);
}

static void check_zones(void) {
    /* This NUC's GNOME desktop: dock at the left, top bar 27 px. */
    tr_wrect_t work = {70, 27, 1850, 1053};
    CHECK(rect_eq(tr_zone_rect(work, TR_ZONE_TOP_LEFT), 70, 27, 925, 526));
    CHECK(rect_eq(tr_zone_rect(work, TR_ZONE_TOP_RIGHT), 995, 27, 925, 526));
    CHECK(rect_eq(tr_zone_rect(work, TR_ZONE_BOTTOM_LEFT), 70, 553, 925, 527));
    CHECK(rect_eq(tr_zone_rect(work, TR_ZONE_BOTTOM_RIGHT), 995, 553, 925, 527));
    CHECK(rect_eq(tr_zone_rect(work, TR_ZONE_LEFT), 70, 27, 925, 1053));
    CHECK(rect_eq(tr_zone_rect(work, TR_ZONE_RIGHT), 995, 27, 925, 1053));
    CHECK(rect_eq(tr_zone_rect(work, TR_ZONE_FULL), 70, 27, 1850, 1053));
    CHECK(rect_eq(tr_zone_rect(work, TR_ZONE_RECT), 70, 27, 1850, 1053));
    CHECK(rect_eq(tr_zone_rect(work, TR_ZONE_INVALID), 70, 27, 1850, 1053));

    /* Odd sizes and offsets. */
    check_tiles(work);
    check_tiles((tr_wrect_t){0, 0, 1920, 1080});
    check_tiles((tr_wrect_t){0, 32, 1920, 1048});
    check_tiles((tr_wrect_t){1920, 0, 2561, 1439});   /* a second monitor */
    check_tiles((tr_wrect_t){-1280, 0, 1280, 1024});  /* a monitor left of the primary */
    check_tiles((tr_wrect_t){0, 0, 3, 3});
}

static void check_detect(void) {
    tr_wrect_t work = {70, 27, 1850, 1053};
    /* A terminal sizes in whole characters: a little short of its quarter still counts. */
    CHECK(tr_zone_detect(work, (tr_wrect_t){70, 27, 918, 515}, false, 32) == TR_ZONE_TOP_LEFT);
    CHECK(tr_zone_detect(work, (tr_wrect_t){70, 27, 880, 515}, false, 32) == TR_ZONE_INVALID);
    CHECK(tr_zone_detect(work, (tr_wrect_t){300, 200, 800, 600}, false, 32) == TR_ZONE_INVALID);
    /* Maximized is full screen whatever its rectangle says. */
    CHECK(tr_zone_detect(work, (tr_wrect_t){0, 0, 10, 10}, true, 32) == TR_ZONE_FULL);
    /* An empty work area matches nothing. */
    CHECK(tr_zone_detect((tr_wrect_t){0, 0, 0, 0}, (tr_wrect_t){0, 0, 0, 0}, false, 32) == TR_ZONE_INVALID);
    CHECK(tr_wrect_near((tr_wrect_t){10, 10, 100, 100}, (tr_wrect_t){12, 8, 97, 103}, 3));
    /* Pulled onto a 1920x1080 screen: 64 px of each side shows, the top never above it. */
    tr_wrect_t scr = {0, 0, 1920, 1080};
    CHECK(rect_eq(tr_wrect_keep_on((tr_wrect_t){100, 100, 400, 300}, scr, 64), 100, 100, 400, 300));
    CHECK(rect_eq(tr_wrect_keep_on((tr_wrect_t){2020, 100, 400, 300}, scr, 64), 1856, 100, 400, 300));
    CHECK(rect_eq(tr_wrect_keep_on((tr_wrect_t){-500, 100, 400, 300}, scr, 64), -336, 100, 400, 300));
    CHECK(rect_eq(tr_wrect_keep_on((tr_wrect_t){100, 1070, 400, 300}, scr, 64), 100, 1016, 400, 300));
    CHECK(rect_eq(tr_wrect_keep_on((tr_wrect_t){100, -280, 400, 300}, scr, 64), 100, 0, 400, 300));
    CHECK(rect_eq(tr_wrect_keep_on((tr_wrect_t){-16384, -16384, 50, 50}, scr, 64), 0, 0, 50, 50));
    CHECK(rect_eq(tr_wrect_keep_on((tr_wrect_t){16384, 16384, 16384, 16384}, scr, 64), 1856, 1016, 16384, 16384));
    CHECK(rect_eq(tr_wrect_keep_on((tr_wrect_t){70, 27, 925, 526}, scr, 64), 70, 27, 925, 526));
    /* A terminal a little short of its quarter fits; a window bigger than it doesn't. */
    tr_wrect_t q = {995, 553, 925, 527};
    CHECK(tr_wrect_inside((tr_wrect_t){995, 553, 918, 513}, q, 2));
    CHECK(tr_wrect_inside((tr_wrect_t){997, 555, 925, 527}, q, 2));
    CHECK(!tr_wrect_inside((tr_wrect_t){998, 553, 925, 527}, q, 2));
    CHECK(!tr_wrect_inside((tr_wrect_t){720, 300, 1200, 800}, q, 2));
    CHECK(!tr_wrect_inside((tr_wrect_t){990, 553, 900, 500}, q, 2));
    CHECK(!tr_wrect_near((tr_wrect_t){10, 10, 100, 100}, (tr_wrect_t){14, 10, 100, 100}, 3));
}

static void check_extents(void) {
    const tr_wextents_t none = {0, 0, 0, 0};
    /* A window-manager frame (Tk, xterm): 1 px sides, 37 px title bar. */
    const tr_wextents_t frame = {1, 1, 37, 1};
    /* GTK client-side decorations: an invisible shadow around the window. */
    const tr_wextents_t shadow = {26, 26, 23, 29};

    tr_wrect_t target = {995, 27, 925, 526};
    tr_wrect_t req = tr_window_request_rect(target, frame, none);
    CHECK(rect_eq(req, 995, 27, 923, 488));
    /* With the frame on, the window shows exactly the target. */
    tr_wrect_t client = {req.x + frame.left, req.y + frame.top, req.w, req.h};
    CHECK(rect_eq(tr_window_visible_rect(client, frame, none), 995, 27, 925, 526));

    req = tr_window_request_rect(target, none, shadow);
    CHECK(rect_eq(req, 969, 4, 977, 578));
    CHECK(rect_eq(tr_window_visible_rect(req, none, shadow), 995, 27, 925, 526));

    CHECK(rect_eq(tr_window_request_rect(target, none, none), 995, 27, 925, 526));
    CHECK(rect_eq(tr_window_visible_rect(target, none, none), 995, 27, 925, 526));

    /* Never asks for a zero or negative size. */
    req = tr_window_request_rect((tr_wrect_t){0, 0, 10, 10}, (tr_wextents_t){20, 20, 40, 20}, none);
    CHECK(req.w == 1 && req.h == 1);
}

static void check_utf8(void) {
    char out[32];
    CHECK(tr_utf8_clean("Terminal", 8, out, sizeof(out)) == 8 && strcmp(out, "Terminal") == 0);
    /* Non-ASCII stays as it is. */
    const char *s = "Caf\xc3\xa9 \xe2\x80\x94 \xf0\x9f\x98\x80";
    CHECK(tr_utf8_clean(s, strlen(s), out, sizeof(out)) == strlen(s) && strcmp(out, s) == 0);
    /* Invalid bytes, overlong forms, surrogates and >U+10FFFF become U+FFFD. */
    CHECK(tr_utf8_clean("a\xff" "b", 3, out, sizeof(out)) == 5 && strcmp(out, "a\xef\xbf\xbd" "b") == 0);
    CHECK(tr_utf8_clean("\xc0\xaf", 2, out, sizeof(out)) == 6);
    CHECK(strcmp(out, "\xef\xbf\xbd\xef\xbf\xbd") == 0);
    CHECK(tr_utf8_clean("\xe0\x80\xaf", 3, out, sizeof(out)) > 0 && strncmp(out, "\xef\xbf\xbd", 3) == 0);
    CHECK(tr_utf8_clean("\xed\xa0\x80", 3, out, sizeof(out)) > 0 && strncmp(out, "\xef\xbf\xbd", 3) == 0);
    CHECK(tr_utf8_clean("\xf4\x90\x80\x80", 4, out, sizeof(out)) > 0 && strncmp(out, "\xef\xbf\xbd", 3) == 0);
    /* A sequence cut short by the end of the input. */
    CHECK(tr_utf8_clean("ab\xe2\x80", 4, out, sizeof(out)) == 8 && strncmp(out, "ab\xef\xbf\xbd", 5) == 0);
    /* Control characters, C1 (U+0085) and NUL included, become spaces. */
    CHECK(tr_utf8_clean("a\nb\tc\x7f" "d\xc2\x85" "e", 10, out, sizeof(out)) == 9);
    CHECK(strcmp(out, "a b c d e") == 0);
    CHECK(tr_utf8_clean("x\0y", 3, out, sizeof(out)) == 3 && strcmp(out, "x y") == 0);
    /* Cut at a character boundary when it doesn't fit. */
    char small[6];
    const char *euro = "\xe2\x82\xac\xe2\x82\xac";   /* two euro signs, 3 bytes each */
    CHECK(tr_utf8_clean(euro, 6, small, sizeof(small)) == 3);
    CHECK(strcmp(small, "\xe2\x82\xac") == 0);
    char tiny[1];
    CHECK(tr_utf8_clean("abc", 3, tiny, sizeof(tiny)) == 0 && tiny[0] == '\0');
    CHECK(tr_utf8_clean(NULL, 5, out, sizeof(out)) == 0 && out[0] == '\0');
    CHECK(tr_utf8_clean("abc", 3, NULL, 0) == 0);
}

int main(void) {
    check_names();
    check_zones();
    check_detect();
    check_extents();
    check_utf8();
    printf("test_window_layout: %d checks passed\n", g_checks);
    return 0;
}
