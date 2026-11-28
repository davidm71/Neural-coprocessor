// fov_region_test.cpp - LR112. The foveated rectangle (src/fov_region.hpp):
//  - FovArea=0 gives EXACTLY the pre-LR112 rectangle for FovNR 1-3 (a copy of
//    the old inline code from gpu1_context.cpp is the reference), over many
//    picture sizes and every slider value;
//  - FovArea=N covers N% of the screen (to the 8-px grid), keeps a box's
//    shape, honours the 16:9 cap and FovFullWidth, stays inside the picture;
//  - region-only (mode 4) uses the same shapes; its band sits where FovBandPos says.
#include "fov_region.hpp"
#include <cmath>
#include <cstdio>

using namespace mgpu::fov;
static int g_n = 0, g_fail = 0;
#define CHECK(c) do { ++g_n; if (!(c)) { ++g_fail; std::printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

// LR111's code, verbatim in substance (gpu1_context.cpp, "FV1/FV2: the full-resolution rectangle").
static rect old_place(unsigned W, unsigned H, int fv_mode, unsigned band, unsigned bpos, bool fullw, unsigned pct)
{
    rect r;
    const unsigned w169 = (unsigned)(((unsigned long long)H * 16ull) / 9ull) & ~7u;
    if (fv_mode == 2)
    {
        r.w = W;
        if (!fullw && w169 >= 64u && w169 < r.w) r.w = w169;
        r.h = (unsigned)(((unsigned long long)H * band) / 100ull) & ~7u;
        if (r.h < 64u) r.h = 64u;
        if (r.h > H) r.h = H;
        r.x = ((W - r.w) / 2u) & ~1u;
        r.y = (unsigned)(((unsigned long long)(H - r.h) * bpos) / 100ull) & ~1u;
    }
    else
    {
        r.w = (unsigned)(((unsigned long long)W * pct) / 100ull) & ~7u;
        r.h = (unsigned)(((unsigned long long)H * pct) / 100ull) & ~7u;
        if (r.w < 64u) r.w = 64u;
        if (r.h < 64u) r.h = 64u;
        if (r.w > W) r.w = W;
        if (r.h > H) r.h = H;
        if ((unsigned long long)r.w * 9ull > (unsigned long long)r.h * 16ull)
            r.w = (unsigned)(((unsigned long long)r.h * 16ull / 9ull) & ~7ull);
        r.x = ((W - r.w) / 2u) & ~1u; r.y = ((H - r.h) / 2u) & ~1u;
    }
    return r;
}
static bool same(const rect &a, const rect &b) { return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h; }
static bool inside(unsigned W, unsigned H, const rect &r)
{
    // sizes on the 8-px grid, or the whole side (area mode snaps to it)
    return r.w >= 64u && r.h >= 64u && r.x + r.w <= W && r.y + r.h <= H &&
           ((r.w % 8u) == 0u || r.w == W) && ((r.h % 8u) == 0u || r.h == H) &&
           (r.x % 2u) == 0u && (r.y % 2u) == 0u;
}

static const unsigned kSizes[][2] = {
    { 1920, 1080 }, { 2560, 1440 }, { 3840, 2160 }, { 3440, 1440 }, { 5120, 1440 }, { 2560, 1600 },
    { 1280, 720 }, { 1600, 900 }, { 2176, 1224 }, { 1024, 768 }, { 2560, 1080 }, { 3840, 1600 },
};

static void test_unchanged()
{
    unsigned n = 0, bad = 0;
    for (const auto &sz : kSizes)
        for (int mode = 1; mode <= 3; ++mode)
            for (unsigned v = 30; v <= 90; ++v)
                for (unsigned bpos = 0; bpos <= 100; bpos += 10)
                    for (int fw = 0; fw < 2; ++fw)
                    {
                        settings s; s.mode = mode; s.pct = v; s.band = v; s.bpos = bpos; s.fullw = fw != 0; s.area = 0;
                        const rect a = place(sz[0], sz[1], s);
                        const rect b = old_place(sz[0], sz[1], mode, v, bpos, fw != 0, v);
                        ++n; if (!same(a, b)) ++bad;
                    }
    CHECK(n > 10000 && bad == 0);   // every FovNR 1-3 rectangle is the pre-LR112 one
    std::printf("  FovArea=0: %u rectangles compared with the LR111 code, %u differ\n", n, bad);
}

static void test_area()
{
    double worst = 0.0;
    for (const auto &sz : kSizes)
    {
        const unsigned W = sz[0], H = sz[1];
        const bool wide = (double)W / (double)H > 16.0 / 9.0 + 1e-6;
        for (unsigned a = 5; a <= 100; a += 5)
        {
            // centre box
            settings s; s.mode = 1; s.area = a;
            rect r = place(W, H, s);
            CHECK(inside(W, H, r));
            const double got = 100.0 * r.w * r.h / ((double)W * H);
            const double cap = wide ? 100.0 * ((double)(((unsigned long long)H * 16ull / 9ull) & ~7ull) * H) / ((double)W * H) : 100.0;
            const double want = a < cap ? (double)a : cap;
            // within one 8-px step of each side (a few % at small sizes, under 1.5% of the screen at 2560x1440)
            const double tol = 100.0 * (8.0 * r.h + 8.0 * r.w + 64.0) / ((double)W * H) + 0.5;
            if (r.w > 64u && r.h > 64u) { CHECK(std::fabs(got - want) <= tol); if (std::fabs(got - want) > worst) worst = std::fabs(got - want); }
            CHECK((unsigned long long)r.w * 9ull <= (unsigned long long)r.h * 16ull);   // never wider than 16:9
            if (!wide && a >= 20u) CHECK(std::fabs((double)r.w / r.h - (double)W / H) < 0.05);   // keeps the picture's shape
            CHECK(r.x == (((W - r.w) / 2u) & ~1u) && r.y == (((H - r.h) / 2u) & ~1u));   // centred
            // band, bottom, both width rules
            for (int fw = 0; fw < 2; ++fw)
            {
                settings b; b.mode = 4; b.shape = 1; b.area = a; b.bpos = 100; b.fullw = fw != 0;
                rect q = place(W, H, b);
                CHECK(inside(W, H, q));
                CHECK(q.y + q.h == H || q.y + q.h == H - 1u);                     // at the bottom
                if (fw || !wide) CHECK(q.w == W);                                  // edge to edge
                else CHECK(q.w < W);                                               // 16:9 on an ultrawide
                const double gq = 100.0 * q.w * q.h / ((double)W * H);
                const double wq = (100.0 * q.w * H / ((double)W * H));             // the most a band that wide can cover
                const double tq = 100.0 * 8.0 * q.w / ((double)W * H) + 0.5;
                if (q.h > 64u && q.h < H) CHECK(std::fabs(gq - a) <= tq);
                if (q.h == H) CHECK(wq <= a + tq);
            }
        }
    }
    std::printf("  FovArea: worst centre-box area error %.2f%% of the screen (8-px grid)\n", worst);
    // the numbers the README quotes, 2560x1440
    {
        settings s; s.mode = 1; s.area = 60; const rect r = place(2560, 1440, s);
        CHECK(std::fabs(100.0 * r.w * r.h / (2560.0 * 1440.0) - 60.0) < 1.0);
        settings o; o.mode = 1; o.pct = 60; const rect q = place(2560, 1440, o);
        CHECK(coverage_x10(2560, 1440, q) >= 355u && coverage_x10(2560, 1440, q) <= 365u);   // FovSize 60 = 36% of the screen
        settings b; b.mode = 4; b.shape = 1; b.band = 67; b.bpos = 100; const rect bb = place(2560, 1440, b);
        CHECK(bb.w == 2560u && bb.y + bb.h >= 1439u && coverage_x10(2560, 1440, bb) >= 660u && coverage_x10(2560, 1440, bb) <= 670u);
    }
}

static void test_region_only()
{
    // mode 4 centre == mode 1's box; mode 4 band == mode 2's band, for the same settings
    for (const auto &sz : kSizes)
        for (unsigned v = 30; v <= 90; v += 7)
            for (unsigned a = 0; a <= 100; a += 25)
            {
                settings c1; c1.mode = 1; c1.pct = v; c1.area = a;
                settings c4 = c1; c4.mode = 4; c4.shape = 0;
                CHECK(same(place(sz[0], sz[1], c1), place(sz[0], sz[1], c4)));
                settings b2; b2.mode = 2; b2.band = v; b2.bpos = 100; b2.area = a;
                settings b4 = b2; b4.mode = 4; b4.shape = 1;
                CHECK(same(place(sz[0], sz[1], b2), place(sz[0], sz[1], b4)));
            }
    CHECK(region_only(4) && !region_only(1) && !region_only(2) && !region_only(3) && !region_only(0));
    CHECK(is_band(2, 0) && is_band(4, 1) && !is_band(4, 0) && !is_band(1, 1) && !is_band(3, 1));
    // the same settings give the same rectangle every frame (NR keeps history)
    settings s; s.mode = 4; s.shape = 1; s.area = 67; s.bpos = 100;
    const rect r0 = place(2560, 1440, s);
    for (int i = 0; i < 100; ++i) CHECK(same(place(2560, 1440, s), r0));
    // feather in pixels: % of the smaller half-size
    rect r; r.w = 2560; r.h = 960;
    CHECK(std::fabs(feather_px(r, 40) - 192.0f) < 0.01f);
    CHECK(feather_px(r, 0) == 0.0f);
    // a tiny picture never goes out of bounds
    settings t; t.mode = 4; t.area = 100;
    const rect tr = place(64, 64, t);
    CHECK(tr.x + tr.w <= 64u && tr.y + tr.h <= 64u);
}

static void test_plan()
{
    // FovNR 0-3: untouched, whatever the pass count
    for (int m = 0; m <= 3; ++m)
        for (unsigned n = 1; n <= 4; ++n)
        {
            const plan_t p = plan(m, n, true);
            CHECK(p.base_passes == n && !p.region_only && !p.region_2nd);
        }
    // Foveation + x1: region only
    { const plan_t p = plan(4, 1, true); CHECK(p.region_only && !p.region_2nd && p.base_passes == 1u); }
    // Foveation + x2: one whole-picture pass, the region gets pass 2
    { const plan_t p = plan(4, 2, true); CHECK(!p.region_only && p.region_2nd && p.base_passes == 1u); }
    // LR114: native (no SR) the same - one whole-picture pass, the region gets pass 2
    { const plan_t p = plan(4, 2, false); CHECK(p.region_2nd && p.base_passes == 1u); }
    { const plan_t p = plan(4, 1, false); CHECK(p.region_only && p.base_passes == 1u); }
    // start-up rule: SR with x2 only together with foveation
    CHECK(sr_allows(1, 0) && sr_allows(1, 4) && !sr_allows(2, 0) && !sr_allows(2, 1) && !sr_allows(2, 3));
    CHECK(sr_allows(2, 4) && !sr_allows(3, 4));
}

static void test_reduced()
{
    unsigned n = 0;
    for (const auto &sz : kSizes)
        for (unsigned sc = 33; sc <= 90; sc += 3)
            for (unsigned a = 10; a <= 100; a += 15)
                for (int band = 0; band < 2; ++band)
                {
                    const unsigned W = sz[0], H = sz[1];
                    const unsigned rw = (unsigned)((unsigned long long)W * sc / 100ull) & ~7u;
                    const unsigned rh = (unsigned)((unsigned long long)H * sc / 100ull) & ~7u;
                    settings s; s.mode = 4; s.shape = band; s.area = a; s.bpos = 100;
                    const rect d = place(W, H, s);
                    const rect r = to_reduced(d, W, H, rw, rh, 16u);
                    ++n;
                    // inside the reduced picture, aligned
                    CHECK(r.x + r.w <= rw && r.y + r.h <= rh);
                    CHECK((r.x % 2u) == 0u && (r.y % 2u) == 0u);
                    CHECK((r.w % 8u) == 0u || r.w == rw);
                    CHECK((r.h % 8u) == 0u || r.h == rh);
                    // covers the region plus the filter's reach (2 reduced px), wherever the picture allows
                    const double x0 = (double)d.x * rw / W, x1 = (double)(d.x + d.w) * rw / W;
                    const double y0 = (double)d.y * rh / H, y1 = (double)(d.y + d.h) * rh / H;
                    CHECK((double)r.x <= (x0 - 2.0 > 0.0 ? x0 - 2.0 : 0.0) + 1e-9);
                    CHECK((double)(r.x + r.w) >= (x1 + 2.0 < rw ? x1 + 2.0 : (double)rw) - 1e-9);
                    CHECK((double)r.y <= (y0 - 2.0 > 0.0 ? y0 - 2.0 : 0.0) + 1e-9);
                    CHECK((double)(r.y + r.h) >= (y1 + 2.0 < rh ? y1 + 2.0 : (double)rh) - 1e-9);
                }
    std::printf("  to_reduced: %u rectangles mapped into the scaled picture\n", n);
    // the README's example: 2560x1440 at 67%, a 30% centre box -> about 30% of the reduced picture (+ margin)
    settings s; s.mode = 4; s.area = 30;
    const rect d = place(2560, 1440, s);
    const unsigned rw = 1712, rh = 960;
    const rect r = to_reduced(d, 2560, 1440, rw, rh, 16u);
    const double share = (double)r.w * r.h / (2560.0 * 1440.0);   // of a full-resolution frame's pixels
    CHECK(share > 0.13 && share < 0.19);
}

int main()
{
    test_plan();
    test_reduced();
    test_unchanged();
    test_area();
    test_region_only();
    std::printf("fov_region_test: %d passed, %d failed\n", g_n - g_fail, g_fail);
    return g_fail == 0 ? 0 : 1;
}
