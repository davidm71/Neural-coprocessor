// mvec_sync.hpp - LR111. The per-frame submit sequence of the motion-vector
// extractor (mvec_extract.cpp: our list on the GAME's queue, two allocators,
// one fence), kept free of D3D12 so tests/mvec_sync_test.cpp runs the very
// code the bridge runs against a fake queue that fails on demand.
//
// What LR110 got wrong (mvec_extract.cpp, the per-frame pass):
//  - `Signal(fence, ++value)`: the value advanced whether or not the Signal
//    worked. ONE failed Signal is covered by the next (higher) one - the queue
//    runs in order - but if it was the last before teardown, the drain waited
//    2 s for a value never signalled and leaked the objects; and a Signal that
//    keeps failing without device removal (out of memory) made EVERY frame wait
//    its full 20 ms on the game's render thread, extracting nothing.
//  - `Close()` unchecked: a list whose recording failed was executed anyway
//    (the runtime does not close such a list).
//  - The allocator to reuse was chosen by a parity bit that flipped even on a
//    frame that submitted nothing (a failed Reset), while the wait assumed
//    "the list before last": the next frame could reset the allocator of the
//    newest list while the GPU was still running it.
//  - `SetEventOnCompletion` unchecked, and the event never checked at build:
//    with a NULL event that call BLOCKS until the fence is reached (D3D12
//    documents this) - no 20 ms bound at all.
// The rules here (gpu_safety.hpp's, applied to this list):
//  1. Each allocator remembers the fence value that covers ITS last list.
//     It is reset only when the fence has passed that value - never by
//     position in a sequence.
//  2. A Signal that failed leaves its list "unknown": its allocator is not
//     reset. The queue runs in order, so the next value that DOES signal
//     covers it; before recording, a bare Signal is tried for exactly that.
//  3. A list whose Close failed is never executed; nothing ran, so its
//     allocator stays free and is used again next frame.
//  4. The fence value advances only on a Signal that succeeded.
//  5. The wait stays bounded: only with an event, only after its
//     registration succeeded, and a timeout is never taken for completion.
//  6. Three failed submissions in a row, or a removed device: the pass stops
//     for this target (the vectors are then simply absent - the bridge's
//     usual "no vectors" path). Teardown frees only what is proven finished.
#pragma once

#include <vector>

namespace mgpu
{
namespace mvsync
{
constexpr unsigned long long REMOVED = ~0ull;   // a removed device's fence reads UINT64_MAX
constexpr unsigned MAX_FAILS = 3u;

inline bool failed(int hr) { return hr < 0; }   // HRESULT as int (32-bit everywhere)

struct ring
{
    unsigned long long fv[2] = { 0ull, 0ull };   // the value covering each allocator's last list (0 = unused)
    bool unknown[2] = { false, false };          // executed, but no Signal covers it yet
    unsigned long long last = 0ull;              // the last value that was signalled successfully
    unsigned next = 0u;                          // the allocator for the next list
    unsigned fails = 0u;                         // failed submissions in a row
    bool off = false;                            // stopped for this target
    bool any_unknown() const { return unknown[0] || unknown[1]; }
};

enum class step
{
    done,            // recorded, executed, signalled
    signal_failed,   // recorded and EXECUTED, but its Signal failed (allocator held)
    busy,            // the allocator's last list is still running: frame skipped
    recover_failed,  // the bare Signal for an unknown list failed: frame skipped
    reset_failed,    // allocator / list Reset failed: nothing recorded
    close_failed,    // Close failed: NOT executed
    off,             // stopped (removed device, or MAX_FAILS)
};
// The list reached the GPU: the caller's state tracking (resource states, the
// barrier on the engine's list) follows it.
inline bool executed(step s) { return s == step::done || s == step::signal_failed; }

namespace detail
{
inline void covered(ring &r, unsigned long long v)
{
    r.last = v;
    for (unsigned q = 0; q < 2u; ++q)
        if (r.unknown[q]) { r.fv[q] = v; r.unknown[q] = false; }
}
template <class G> inline step fail(ring &r, G &g, step s)
{
    if (++r.fails >= MAX_FAILS || g.removed()) r.off = true;
    return s;
}
} // namespace detail

// One frame. G provides:
//   unsigned long long completed();        the fence's completed value
//   bool has_event();                      a completion event exists
//   int  register_wait(unsigned long long); SetEventOnCompletion on that event
//   void wait(unsigned ms);                bounded wait on that event
//   int  reset(unsigned p);                allocator p and the list
//   void record();                         the commands (cannot fail)
//   int  close();
//   void execute();
//   int  signal(unsigned long long v);     queue Signal(fence, v)
//   bool removed();                        the device is gone
template <class G> inline step run(ring &r, G &g, unsigned wait_ms)
{
    if (r.off) return step::off;
    const unsigned long long c0 = g.completed();
    if (c0 == REMOVED) { r.off = true; return step::off; }
    // Rule 2: cover a list whose Signal failed before anything else.
    if (r.any_unknown())
    {
        const unsigned long long v = r.last + 1ull;
        if (failed(g.signal(v))) return detail::fail(r, g, step::recover_failed);
        detail::covered(r, v);
    }
    // Rule 1 + 5: this allocator's own list must be finished.
    const unsigned p = r.next;
    const unsigned long long need = r.fv[p];
    if (g.completed() < need)
    {
        if (g.has_event() && !failed(g.register_wait(need))) g.wait(wait_ms);
        const unsigned long long c = g.completed();
        if (c == REMOVED) { r.off = true; return step::off; }
        if (c < need) return step::busy;
    }
    if (failed(g.reset(p))) return detail::fail(r, g, step::reset_failed);
    g.record();
    if (failed(g.close())) return detail::fail(r, g, step::close_failed);   // rule 3
    g.execute();
    r.next = p ^ 1u;
    const unsigned long long v = r.last + 1ull;
    if (failed(g.signal(v)))
    {
        r.unknown[p] = true;   // rule 2: held until a later value covers it
        return detail::fail(r, g, step::signal_failed);
    }
    r.fv[p] = v;   // rule 4
    detail::covered(r, v);
    r.fails = 0u;
    return step::done;
}

// Teardown: the value to drain, and whether objects may be freed. A list no
// successful Signal covers can only be proven finished by device removal.
inline unsigned long long drain_value(const ring &r) { return r.last; }
inline bool may_free(const ring &r, bool drained, bool removed)
{
    return removed || (drained && !r.any_unknown());
}
// ---- LR115: WHO OWNS THE VIRTUAL TARGET ----
// The pass writes a virtual velocity target that ReShade created for us. Up
// to LR114 the D3D12 objects were kept when completion was unproven, but the
// CALLERS still disposed of the target - destroyed at once at shutdown, or
// buried for 8 frames on a resolution change or a contract title - although
// the unfinished list writes it. Now the objects AND the target are one
// bundle with one owner:
//  - completion proven (drained, nothing outstanding, or device removed): the
//    bundle is freed now - the objects released, the target to the grave (or
//    destroyed at shutdown, as before);
//  - not proven: the whole bundle is KEPT. Every frame a non-blocking look at
//    its own fence (no wait) frees it once the fence passes its value, or the
//    device is gone. A list whose Signal failed has no value that can pass:
//    only device removal frees it. What is still kept at shutdown is leaked.
// The grave never destroys early: a target waits its full GRAVE_FRAMES (the
// game's queue may still copy it - the R277 tap), however many are waiting.
struct hold
{
    unsigned long long value = 0ull;   // the fence value covering the bundle's last list
    bool unknown = false;              // a list ran that no successful Signal covers
};
inline hold hold_of(const ring &r) { hold h; h.value = r.last; h.unknown = r.any_unknown(); return h; }

// Completion of a kept bundle, read without waiting.
inline bool kept_can_free(const hold &h, unsigned long long completed, bool removed)
{
    if (removed || completed == REMOVED) return true;   // a removed device runs nothing
    if (h.unknown) return false;                         // nothing can prove it
    return completed >= h.value;
}

template <class B> struct keeper
{
    struct item { B b; hold h; };
    std::vector<item> kept;
    // At release time, after the bounded drain. Returns true when freed now.
    template <class Free> bool release(const B &b, bool proven, const hold &h, Free free_bundle)
    {
        if (proven) { free_bundle(b); return true; }
        kept.push_back(item{ b, h });
        return false;
    }
    // Non-blocking: completed(b) reads the bundle's own fence, removed(b) asks
    // its device. Frees what is now proven; returns how many.
    template <class Completed, class Removed, class Free>
    unsigned poll(Completed completed, Removed removed, Free free_bundle)
    {
        unsigned n = 0;
        for (size_t i = 0; i < kept.size();)
        {
            if (kept_can_free(kept[i].h, completed(kept[i].b), removed(kept[i].b)))
            {
                free_bundle(kept[i].b);
                kept.erase(kept.begin() + (long)i);
                ++n;
            }
            else ++i;
        }
        return n;
    }
};

// The grave: a proven target waits `frames` rendered frames, never fewer.
template <class R> struct graveyard
{
    struct grave { R r; unsigned long long due; };
    std::vector<grave> v;
    void bury(const R &r, unsigned long long now, unsigned long long frames) { v.push_back(grave{ r, now + frames }); }
    // all: at shutdown (the device is being destroyed - as before).
    template <class Destroy> unsigned reap(unsigned long long now, bool all, Destroy destroy)
    {
        unsigned n = 0;
        for (size_t i = 0; i < v.size();)
            if (all || now >= v[i].due) { destroy(v[i].r); v.erase(v.begin() + (long)i); ++n; }
            else ++i;
        return n;
    }
};
} // namespace mvsync
} // namespace mgpu
