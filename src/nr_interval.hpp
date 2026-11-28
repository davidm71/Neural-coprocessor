// ---------------------------------------------------------------------------
// nr_interval.hpp - NE1. Neural rendering on 1 of every N real frames; the
// frames in between show the LAST neural frame, moved into place with the
// game's motion vectors (nrreuse.cpp). Portable rules, tested in
// tests/nr_interval_test.cpp.
//
// NrInterval (mgpu.ini, live in the panel):
//   1  every real frame is neural-rendered - exactly as before NE1;
//   2  1 in 2: NR, reuse, NR, reuse, ...
//   3  1 in 3: NR, reuse, reuse, NR, ...
//
// A frame reuses only when ALL of these hold; otherwise it is neural-rendered
// as before (never a frame without NR when NR would have run):
//   - NrInterval > 1, and the neural stage would run this frame (not off, not
//     the game's own frame for a menu - HL3);
//   - the plain presenting path (no profile run, no split / input view);
//   - this frame's motion vectors arrived (no vectors = no way to move pixels);
//   - a kept neural frame exists, of the output's size and format, and the
//     warp pipeline is built;
//   - nothing asked for a fresh neural frame: NR reset its own history, the
//     last warp found a camera cut, the interval was just changed;
//   - fewer than N-1 frames reused since the last neural frame;
//   - the kept frame is not too old in GAME frames (a stall or a skipped run
//     of frames would stretch the warp too far): at most 2 x N.
// ---------------------------------------------------------------------------
#pragma once

namespace mgpu
{
namespace nr_interval
{
const int MIN_N = 1, MAX_N = 3;

inline int clamp_n(int n) { return n < MIN_N ? MIN_N : (n > MAX_N ? MAX_N : n); }

// The oldest kept frame (in game frames) a warp may start from.
inline unsigned long long max_age(int n) { return 2ull * (unsigned long long)clamp_n(n); }

enum class why : int
{
    reuse = 0,       // this frame shows the warped neural frame
    every = 1,       // NrInterval 1: neural every frame
    nr_off = 2,      // the neural stage does not run this frame anyway
    path = 3,        // profile / split / input view: not the plain path
    no_mv = 4,       // no motion vectors this frame
    no_hist = 5,     // nothing kept yet, or the warp is not available
    fresh = 6,       // a fresh neural frame was asked for (reset, cut, change)
    due = 7,         // N-1 frames reused already: neural this time
    stale = 8,       // the kept frame is too many game frames old
};

struct in
{
    int interval = 1;                 // NrInterval
    bool nr_on = false;               // the neural stage would run this frame
    bool plain_path = false;          // !profile && present_mode == 0
    bool mv_ok = false;               // this frame's vectors are here and usable
    bool hist_ok = false;             // a kept frame of the right size/format + a built warp
    bool fresh = false;               // reset / cut / interval change pending
    unsigned reused_since_nr = 0;     // frames reused since the last neural frame
    unsigned long long age = 0;       // game frames between the kept frame and this one
};

inline why decide(const in &c)
{
    const int n = clamp_n(c.interval);
    if (n <= 1) return why::every;
    if (!c.nr_on) return why::nr_off;
    if (!c.plain_path) return why::path;
    if (!c.mv_ok) return why::no_mv;
    if (!c.hist_ok) return why::no_hist;
    if (c.fresh) return why::fresh;
    if (c.reused_since_nr + 1u >= (unsigned)n) return why::due;
    if (c.age == 0ull || c.age > max_age(n)) return why::stale;
    return why::reuse;
}

inline bool reuse(const in &c) { return decide(c) == why::reuse; }

inline const char *text(why w)
{
    switch (w)
    {
    case why::reuse:   return "reused (warped neural frame)";
    case why::every:   return "neural every frame (NrInterval=1)";
    case why::nr_off:  return "neural stage not running this frame";
    case why::path:    return "not the plain presenting path";
    case why::no_mv:   return "no motion vectors this frame";
    case why::no_hist: return "no kept neural frame / warp not available";
    case why::fresh:   return "a fresh neural frame was needed (reset, cut or change)";
    case why::due:     return "neural frame due";
    case why::stale:   return "kept neural frame too old";
    }
    return "?";
}

// ---- LR108: the controller's state, one per stream (bridge thread) ----
//
// kept_fi is the ACCEPTED neural frame - the only one a reused frame may start
// from. It is set only when that frame's whole neural path succeeded (every NR
// pass, and DLSS SR or the rebuild when they ran) AND its copy was taken. A
// failed neural frame, a reused frame whose warp could not run, and any frame
// shown without NR (stage off, a menu, a profile or split view) clear it and
// ask for a fresh neural frame, so nothing older than the last good neural
// frame can ever be warped onto the screen.
//
// last_nr_fi is the last neural frame that SUCCEEDED: NR's, SR's and TC1's
// own history is that frame, so their vectors span the game frames since it.
struct tracker
{
    unsigned long long kept_fi = 0;      // 0: nothing a reuse may start from
    unsigned long long last_nr_fi = 0;   // 0: no neural frame yet this run
    unsigned reused = 0;                 // reused frames since kept_fi
    bool fresh = true;                   // the next frame must be neural

    void reset() { *this = tracker{}; }

    // A frame on which NR was recorded. ok: every neural step wrote its
    // output. kept: that output was copied for reuse.
    void neural(bool ok, bool kept, unsigned long long fi)
    {
        reused = 0;
        if (ok)
        {
            last_nr_fi = fi;
            kept_fi = kept ? fi : 0ull;
            fresh = !kept;
        }
        else
        {
            kept_fi = 0ull;   // never reuse anything from before a failure
            fresh = true;
        }
    }
    // A frame that showed the warped kept frame. ok: the warp ran.
    void reused_frame(bool ok)
    {
        if (ok) { ++reused; return; }
        kept_fi = 0ull; reused = 0; fresh = true;
    }
    // A frame shown without NR at all.
    void skipped() { kept_fi = 0ull; reused = 0; fresh = true; }

    // Game frames between the kept frame and `g` (0: nothing kept / not after it).
    unsigned long long age(unsigned long long g) const { return (kept_fi != 0ull && g > kept_fi) ? g - kept_fi : 0ull; }
    // Game frames since the last good neural frame, for NR / SR / TC1 vectors
    // (1 with none yet; 64 at most - a resync, not motion).
    unsigned long long span(unsigned long long g) const
    {
        if (last_nr_fi == 0ull || g <= last_nr_fi) return 1ull;
        const unsigned long long d = g - last_nr_fi;
        return d > 64ull ? 64ull : d;
    }
};

// ---- LR108: descriptor-set lifetime ----
// The warp writes its descriptors into one of two shader-visible sets, by the
// frame's parity, while recording. A set may be rewritten only when the last
// list that used it has finished on the GPU: `completed` is the neural fence's
// completed value, `last_use` the value that list signals. (The neural stage
// records a new list only after the previous one completed - one list in
// flight - so this always holds; the warp checks it anyway, without waiting,
// and refuses rather than rewrite a set in use.)
inline bool set_free(unsigned long long completed, unsigned long long last_use)
{
    return completed >= last_use;
}

// ---- LR108: the reprojection rule the warp shader uses ----
// A pixel at uv (0..1) reads the kept frame at uv + mv * s / mv_size, where mv
// is the game's vector at that pixel (one game frame of motion, pointing to
// where the pixel was in the previous frame) and s = sign * game scale * k, k
// = game frames since the kept frame. Exact when k == 1 (NrInterval 2 with the
// neural card keeping up: every reused frame is one frame after its neural
// frame). For k > 1 (NrInterval 3's second reused frame, or skipped frames) it
// assumes the motion of the last frame held for all k - see the README's NE1
// limitations and tests/nr_interval_test.cpp's motion cases.
inline void reproject(float u, float v, float mvx, float mvy, float sx, float sy, unsigned mvw, unsigned mvh,
                      float &ou, float &ov)
{
    ou = u + mvx * sx / (float)(mvw ? mvw : 1u);
    ov = v + mvy * sy / (float)(mvh ? mvh : 1u);
}

// A warp that could not use most of the picture (a camera cut, a fast turn):
// the next frame is neural-rendered whatever the count says.
inline bool cut(unsigned long long px, unsigned long long rejected)
{
    return px > 0ull && rejected * 100ull > px * 60ull;
}

// ---- NE2 (LR109): even timing - hold reused frames to the neural delay ----
// A reused frame is ready far sooner after its capture than a neural one (the
// warp is short, NR is not). Shown as soon as it is ready, every other real
// frame comes early: at 50 real fps with NR 10 ms and the warp 1 ms, frames
// are ready at 10, 21, 50, 61 ms - gaps 11, 29 instead of 20, 20. The display
// thread therefore waits with a reused frame until capture + the average
// delay of the NEURAL frames, so every real frame reaches the screen the same
// time after capture. The neural card's work is unchanged; only when the
// display thread starts that frame's group moves. All times in ms.
struct level
{
    double delay = 0.0;    // capture -> ready, neural frames, slow average
    unsigned n = 0;        // neural frames measured (no hold before kMin)
    static constexpr unsigned kMin = 4;
    void reset() { delay = 0.0; n = 0; }
    // A neural frame was ready d ms after capture (impossible values ignored).
    void neural(double d)
    {
        if (!(d > 0.0) || d > 200.0) return;
        delay = (n == 0) ? d : delay + (d - delay) * 0.125;
        if (n < 1000000u) ++n;
    }
    // How long a reused frame that was ready d ms after capture waits: up to
    // the neural delay, never more than cap (about one real-frame interval),
    // nothing under 0.25 ms (below timer accuracy, and not visible).
    double hold(double d, double cap) const
    {
        if (n < kMin || d < 0.0 || !(cap > 0.0)) return 0.0;
        const double h = delay - d;
        if (h < 0.25) return 0.0;
        return h > cap ? cap : h;
    }
};

// LR116: how long a reused frame may be held at the hand-off. The NEXT game
// frame reaches the bridge about one frame interval after this one did, so
// the hold must end 1 ms before (bridge start of this frame + gap). LR110
// counted from the GAME'S capture instead: with a pipeline several frames deep
// (a field log: 74 ms capture -> hand-off at 25 ms frames) that deadline had
// passed before the hold began, and NO reused frame was ever held. All ms;
// since_start = from the bridge starting on this frame to now. At most 30 ms.
inline double hold_limit(double gap, double since_start)
{
    if (!(gap > 0.0)) return 0.0;
    double lim = gap - 1.0 - (since_start > 0.0 ? since_start : 0.0);
    if (lim > 30.0) lim = 30.0;
    return lim > 0.0 ? lim : 0.0;
}

}   // namespace nr_interval
}   // namespace mgpu
