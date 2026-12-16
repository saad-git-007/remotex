#include "tr_window_layout.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const struct {
    tr_zone_t zone;
    const char *name;
} k_zone_names[] = {
    {TR_ZONE_FULL, "full"},
    {TR_ZONE_LEFT, "left"},
    {TR_ZONE_RIGHT, "right"},
    {TR_ZONE_TOP, "top"},
    {TR_ZONE_BOTTOM, "bottom"},
    {TR_ZONE_TOP_LEFT, "top-left"},
    {TR_ZONE_TOP_RIGHT, "top-right"},
    {TR_ZONE_BOTTOM_LEFT, "bottom-left"},
    {TR_ZONE_BOTTOM_RIGHT, "bottom-right"},
    {TR_ZONE_RECT, "rect"},
};

tr_zone_t tr_zone_parse(const char *name) {
    if (!name) return TR_ZONE_INVALID;
    for (size_t i = 0; i < sizeof(k_zone_names) / sizeof(k_zone_names[0]); ++i) {
        if (strcmp(name, k_zone_names[i].name) == 0) return k_zone_names[i].zone;
    }
    return TR_ZONE_INVALID;
}

const char *tr_zone_name(tr_zone_t zone) {
    for (size_t i = 0; i < sizeof(k_zone_names) / sizeof(k_zone_names[0]); ++i) {
        if (k_zone_names[i].zone == zone) return k_zone_names[i].name;
    }
    return NULL;
}

tr_wrect_t tr_zone_rect(tr_wrect_t a, tr_zone_t zone) {
    const int hw = a.w / 2;
    const int hh = a.h / 2;
    switch (zone) {
    case TR_ZONE_LEFT:         return (tr_wrect_t){a.x, a.y, hw, a.h};
    case TR_ZONE_RIGHT:        return (tr_wrect_t){a.x + hw, a.y, a.w - hw, a.h};
    case TR_ZONE_TOP:          return (tr_wrect_t){a.x, a.y, a.w, hh};
    case TR_ZONE_BOTTOM:       return (tr_wrect_t){a.x, a.y + hh, a.w, a.h - hh};
    case TR_ZONE_TOP_LEFT:     return (tr_wrect_t){a.x, a.y, hw, hh};
    case TR_ZONE_TOP_RIGHT:    return (tr_wrect_t){a.x + hw, a.y, a.w - hw, hh};
    case TR_ZONE_BOTTOM_LEFT:  return (tr_wrect_t){a.x, a.y + hh, hw, a.h - hh};
    case TR_ZONE_BOTTOM_RIGHT: return (tr_wrect_t){a.x + hw, a.y + hh, a.w - hw, a.h - hh};
    case TR_ZONE_FULL:
    case TR_ZONE_RECT:
    case TR_ZONE_INVALID:
    default:                   return a;
    }
}

bool tr_wrect_near(tr_wrect_t a, tr_wrect_t b, int tol) {
    return abs(a.x - b.x) <= tol && abs(a.y - b.y) <= tol &&
           abs((a.x + a.w) - (b.x + b.w)) <= tol &&
           abs((a.y + a.h) - (b.y + b.h)) <= tol;
}

tr_wrect_t tr_wrect_keep_on(tr_wrect_t r, tr_wrect_t area, int margin) {
    int mx = r.w < margin ? r.w : margin, my = r.h < margin ? r.h : margin;
    if (mx > area.w) mx = area.w;
    if (my > area.h) my = area.h;
    const int x_lo = area.x + mx - r.w, x_hi = area.x + area.w - mx;
    const int y_lo = area.y, y_hi = area.y + area.h - my;
    if (r.x < x_lo) r.x = x_lo;
    if (r.x > x_hi) r.x = x_hi;
    if (r.y > y_hi) r.y = y_hi;
    if (r.y < y_lo) r.y = y_lo;
    return r;
}

bool tr_wrect_inside(tr_wrect_t inner, tr_wrect_t outer, int tol) {
    return inner.x >= outer.x - tol && inner.y >= outer.y - tol &&
           inner.x + inner.w <= outer.x + outer.w + tol &&
           inner.y + inner.h <= outer.y + outer.h + tol;
}

tr_zone_t tr_zone_detect(tr_wrect_t work, tr_wrect_t visible, bool maximized, int tol) {
    if (maximized) return TR_ZONE_FULL;
    static const tr_zone_t order[] = {
        TR_ZONE_TOP_LEFT, TR_ZONE_TOP_RIGHT, TR_ZONE_BOTTOM_LEFT, TR_ZONE_BOTTOM_RIGHT,
        TR_ZONE_LEFT, TR_ZONE_RIGHT, TR_ZONE_TOP, TR_ZONE_BOTTOM, TR_ZONE_FULL,
    };
    if (work.w <= 0 || work.h <= 0) return TR_ZONE_INVALID;
    for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); ++i) {
        if (tr_wrect_near(tr_zone_rect(work, order[i]), visible, tol)) return order[i];
    }
    return TR_ZONE_INVALID;
}

tr_wrect_t tr_window_visible_rect(tr_wrect_t c, tr_wextents_t f, tr_wextents_t s) {
    return (tr_wrect_t){
        c.x - f.left + s.left,
        c.y - f.top + s.top,
        c.w + f.left + f.right - s.left - s.right,
        c.h + f.top + f.bottom - s.top - s.bottom,
    };
}

tr_wrect_t tr_window_request_rect(tr_wrect_t v, tr_wextents_t f, tr_wextents_t s) {
    tr_wrect_t r = {
        v.x - s.left,
        v.y - s.top,
        v.w - f.left - f.right + s.left + s.right,
        v.h - f.top - f.bottom + s.top + s.bottom,
    };
    if (r.w < 1) r.w = 1;
    if (r.h < 1) r.h = 1;
    return r;
}

size_t tr_utf8_clean(const char *in, size_t len, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    const unsigned char *s = (const unsigned char *)in;
    size_t o = 0;
    size_t i = 0;
    while (s && i < len) {
        const unsigned char c = s[i];
        uint32_t cp = 0;
        size_t n = 0;
        if (c < 0x80) {
            cp = c;
            n = 1;
        } else if (c >= 0xC2 && c <= 0xDF) {
            cp = c & 0x1Fu;
            n = 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            cp = c & 0x0Fu;
            n = 3;
        } else if (c >= 0xF0 && c <= 0xF4) {
            cp = c & 0x07u;
            n = 4;
        }
        bool ok = n > 0 && n <= len - i;
        for (size_t k = 1; ok && k < n; ++k) {
            if ((s[i + k] & 0xC0u) != 0x80u) ok = false;
            else cp = (cp << 6) | (s[i + k] & 0x3Fu);
        }
        if (ok && n == 3 && (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu))) ok = false;
        if (ok && n == 4 && (cp < 0x10000u || cp > 0x10FFFFu)) ok = false;

        char buf[4];
        size_t blen;
        if (!ok) {
            buf[0] = (char)0xEF;
            buf[1] = (char)0xBF;
            buf[2] = (char)0xBD;
            blen = 3;
            i += 1;
        } else if (cp < 0x20u || (cp >= 0x7Fu && cp <= 0x9Fu)) {
            buf[0] = ' ';
            blen = 1;
            i += n;
        } else {
            memcpy(buf, s + i, n);
            blen = n;
            i += n;
        }
        if (blen + 1 > cap - o) break;
        memcpy(out + o, buf, blen);
        o += blen;
    }
    out[o] = '\0';
    return o;
}
