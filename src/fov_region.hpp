// fov_region.hpp - LR112. Where the full-resolution foveated rectangle goes,
// for every FovNR mode, kept free of D3D12 so tests/fov_region_test.cpp checks
// it (gpu1_context.cpp calls this; it used to compute the same inline).
//
// Modes (FovNR):
//   1 centre box   over the reduced picture   (FV1)
//   2 band         over the reduced picture   (FV2/FV3)
//   3 centre box,  2nd pass over the 1x picture (FV4)
//   4 REGION ONLY  (LR112): no reduced pass at all - the region is neural
//     rendered at full resolution, everything outside it is the game's own
//     picture untouched; FovShape picks centre box (0) or band (1).
//
// Size, two ways:
//   FovArea = 0 (default): as before - FovSize % of EACH SIDE for a box
//     (60% -> 36% of the screen), FovBand % of the HEIGHT for a band.
//   FovArea = 1..100: % of the SCREEN AREA. A box keeps the picture's shape
//     (each side x sqrt(area)), a band keeps its width rule and gets the
//     height that makes the area. With FovArea=0 the rectangle is exactly
//     the pre-LR112 one, to the pixel (tested against a copy of that code).
//
// Never wider than 16:9 of the height (FV3: an ultrawide's extra width is
// periphery) unless FovFullWidth=1 for a band. A box capped that way grows
// taller to keep its area, up to the full height. Sizes are multiples of 8,
// at least 64 px, inside the picture; positions even.
#pragma once

namespace mgpu
{
namespace fov
{
struct rect { unsigned x = 0, y = 0, w = 0, h = 0; };

struct settings
{
    int mode = 0;          // FovNR 0..4
    int shape = 0;         // FovShape (mode 4): 0 centre box, 1 band
    unsigned pct = 60;     // FovSize: box side, % of each side (30..90)
    unsigned band = 50;    // FovBand: band height, % of the height (30..90)
    unsigned bpos = 50;    // FovBandPos: 0 top .. 100 bottom
    bool fullw = false;    // FovFullWidth: band edge to edge on an ultrawide
    unsigned area = 0;     // FovArea: 0 = the two above; 1..100 = % of the screen
};

inline bool is_band(int mode, int shape) { return mode == 2 || (mode == 4 && shape == 1); }
inline bool region_only(int mode) { return mode == 4; }

namespace detail
{
inline unsigned clampu(unsigned v, unsigned lo, unsigned hi) { return v < lo ? lo : (v > hi ? hi : v); }
// a multiple of 8 nearest to v (area mode: closest to the asked-for size)
inline unsigned near8(double v) { if (v < 0.0) v = 0.0; return ((unsigned)(v + 4.0)) & ~7u; }
// area mode: a size within one 8-px step of the whole side IS the whole side
// (NR takes a full-picture extent that is not a multiple of 8 - the unreduced
// frame is evaluated that way - and a 4-px strip left over would put a soft
// edge along that side).
inline unsigned fit(double v, unsigned full)
{
    unsigned n = near8(v);
    if (n + 8u > full) return full;
    return clampu(n, 64u, full);
}
inline double isqrt(double a)   // portable sqrt without <cmath> in the header
{
    if (a <= 0.0) return 0.0;
    double x = a > 1.0 ? a : 1.0;
    for (int i = 0; i < 40; ++i) x = 0.5 * (x + a / x);
    return x;
}
} // namespace detail

inline rect place(unsigned W, unsigned H, const settings &s)
{
    rect r;
    if (W < 64u || H < 64u) { r.w = W; r.h = H; return r; }
    const unsigned w169 = (unsigned)(((unsigned long long)H * 16ull) / 9ull) & ~7u;
    if (is_band(s.mode, s.shape))
    {
        r.w = W;
        if (!s.fullw && w169 >= 64u && w169 < r.w) r.w = w169;
        if (s.area == 0u)
        {
            r.h = (unsigned)(((unsigned long long)H * s.band) / 100ull) & ~7u;
            if (r.h < 64u) r.h = 64u;
            if (r.h > H) r.h = H;
        }
        else
        {
            const double want = (double)W * (double)H * (double)detail::clampu(s.area, 1u, 100u) / 100.0;
            r.h = detail::fit(want / (double)r.w, H);
        }
        r.x = ((W - r.w) / 2u) & ~1u;
        r.y = (unsigned)(((unsigned long long)(H - r.h) * detail::clampu(s.bpos, 0u, 100u)) / 100ull) & ~1u;
        return r;
    }
    if (s.area == 0u)
    {
        r.w = (unsigned)(((unsigned long long)W * s.pct) / 100ull) & ~7u;
        r.h = (unsigned)(((unsigned long long)H * s.pct) / 100ull) & ~7u;
        if (r.w < 64u) r.w = 64u;
        if (r.h < 64u) r.h = 64u;
        if (r.w > W) r.w = W;
        if (r.h > H) r.h = H;
        if ((unsigned long long)r.w * 9ull > (unsigned long long)r.h * 16ull)   // FV3: never wider than 16:9
            r.w = (unsigned)(((unsigned long long)r.h * 16ull / 9ull) & ~7ull);
    }
    else
    {
        const double a = (double)detail::clampu(s.area, 1u, 100u) / 100.0;
        const double A = (double)W * (double)H * a;
        const double side = detail::isqrt(a);
        double w = (double)W * side, h = (double)H * side;   // the picture's own shape
        if (w * 9.0 > h * 16.0)   // FV3 cap (ultrawide): a 16:9 box of that area instead
        {
            h = detail::isqrt(A * 9.0 / 16.0);
            if (h > (double)H) h = (double)H;   // the most a 16:9 box can cover there
            w = h * 16.0 / 9.0;
        }
        r.h = detail::fit(h, H);
        r.w = detail::fit(w, W);
        if ((unsigned long long)r.w * 9ull > (unsigned long long)r.h * 16ull)
            r.w = (unsigned)(((unsigned long long)r.h * 16ull / 9ull) & ~7ull);
    }
    r.x = ((W - r.w) / 2u) & ~1u;
    r.y = ((H - r.h) / 2u) & ~1u;
    return r;
}

// ---- LR113/LR114: what runs, from the panel's Foveation (Off / Centre / Band)
// and Passes. LR114: every NR pass, the region's included, runs at the
// Resolution scale with Custom scale on, and at native resolution with it off. The panel writes FovNR=4 + FovShape; the pass count decides:
//   x1 -> region only: the region is the only NR (the rest is the game's picture);
//   x2 -> the whole picture gets pass 1 (reduced, as at x1 without foveation),
//         then the region alone gets pass 2 on top of that (FovNR=3's "centre
//         2x", now also as a band). The reduced chain itself runs ONE pass.
// FovNR 1-3 from an older mgpu.ini keep their meaning (and need x1, as before).
struct plan_t
{
    unsigned base_passes = 1;   // passes of the whole-picture (reduced) chain
    bool region_only = false;   // x1: no whole-picture NR at all
    bool region_2nd = false;    // x2: the region gets the second pass
};
inline plan_t plan(int mode, unsigned passes, bool sr_ready)
{
    plan_t p;
    p.base_passes = passes ? passes : 1u;
    if (mode != 4) return p;   // FovNR 0-3: unchanged
    (void)sr_ready;
    if (passes <= 1u) { p.region_only = true; return p; }
    // LR114: the whole-picture chain runs ONE pass, scaled or native; the
    // second pass is the region's (in the scaled picture with Custom scale,
    // at native resolution without).
    p.base_passes = 1u;
    p.region_2nd = true;
    return p;
}
// At stream start Super Resolution refuses Passes above 1 (see plan) - except
// x2 with foveation (FovNR=4), where the chain itself runs one pass.
inline bool sr_allows(unsigned passes, int mode) { return passes <= 1u || (passes == 2u && mode == 4); }

// ---- LR114: Scaling On - the region from the SCALED picture ----
// The rectangle (in display pixels) mapped into the reduced picture the
// scaled pass works on (rw x rh of the W x H display), grown by `margin`
// reduced pixels on every side so the enlarging filter (up to 2 taps out) never
// reads pixels NR did not write this frame. Even position, width / height a
// multiple of 8 (or the whole side), at least 64, inside rw x rh.
inline rect to_reduced(const rect &d, unsigned W, unsigned H, unsigned rw, unsigned rh, unsigned margin)
{
    rect r;
    if (W == 0u || H == 0u || rw == 0u || rh == 0u) return r;
    auto axis = [&](unsigned p0, unsigned len, unsigned full, unsigned rfull, unsigned &o0, unsigned &olen)
    {
        const unsigned long long a = (unsigned long long)p0 * rfull / full;                                   // floor
        const unsigned long long b = ((unsigned long long)(p0 + len) * rfull + full - 1ull) / full;            // ceil
        long long lo = (long long)a - (long long)margin, hi = (long long)b + (long long)margin;
        if (lo < 0) lo = 0;
        if (hi > (long long)rfull) hi = (long long)rfull;
        lo &= ~1ll;
        unsigned n = (unsigned)(hi - lo);
        n = (n + 7u) & ~7u;
        if (n < 64u) n = 64u;
        if (n >= rfull) { o0 = 0u; olen = rfull; return; }
        if ((unsigned long long)lo + n > rfull) lo = (long long)((rfull - n) & ~1u);
        o0 = (unsigned)lo; olen = n;
    };
    axis(d.x, d.w, W, rw, r.x, r.w);
    axis(d.y, d.h, H, rh, r.y, r.h);
    return r;
}

// Share of the screen the rectangle covers, in tenths of a percent.
inline unsigned coverage_x10(unsigned W, unsigned H, const rect &r)
{
    if (W == 0u || H == 0u) return 0u;
    return (unsigned)(((unsigned long long)r.w * r.h * 1000ull + ((unsigned long long)W * H) / 2ull) /
                      ((unsigned long long)W * H));
}

// The soft edge in pixels, as the rebuild shader takes it: % of the
// rectangle's smaller half-size (FovFeather, or FovOnlyFeather in mode 4).
inline float feather_px(const rect &r, int feather_pct)
{
    const unsigned mn = r.w < r.h ? r.w : r.h;
    return (float)mn * 0.5f * (float)feather_pct / 100.0f;
}
} // namespace fov
} // namespace mgpu
