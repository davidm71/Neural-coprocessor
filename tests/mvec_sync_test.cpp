// mvec_sync_test.cpp - LR111. Fault injection for the motion-vector
// extractor's per-frame submit sequence (src/mvec_sync.hpp): failed fence
// Signal, failed Close, failed Reset, no completion event, failed event
// registration, a slow or stalled GPU, device removal, and repeated
// build/teardown cycles. A fake in-order queue checks the one rule that
// matters most: an allocator is never reset while a list on it may run.
#include "mvec_sync.hpp"
#include <cstdio>
#include <deque>
#include <vector>

using namespace mgpu::mvsync;

static int g_n = 0, g_fail = 0;
#define CHECK(c) do { ++g_n; if (!(c)) { ++g_fail; std::printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

// An in-order queue. Entries are lists (on an allocator) or fence signals.
// The GPU finishes `speed` entries per frame (0 = stalled).
struct fake
{
    struct entry { bool list; unsigned alloc; unsigned long long v; };
    std::deque<entry> q;
    unsigned long long done_v = 0;
    unsigned pending_on[2] = { 0, 0 };   // lists not yet finished, per allocator
    bool is_removed = false;
    // fault switches (counts: fail the next N calls; ~0u = always)
    unsigned fail_close = 0, fail_signal = 0, fail_reset = 0, fail_register = 0;
    bool event = true;
    // what happened
    unsigned violations = 0;      // an allocator reset while one of its lists was pending
    unsigned exec_unclosed = 0;   // a list executed after a failed Close
    unsigned null_waits = 0;      // a wait registered with no event (would block forever)
    unsigned waits = 0, executes = 0;
    bool closed_ok = false;
    unsigned cur = 0;
    unsigned long long max_signalled = 0;

    static bool take(unsigned &n) { if (n == 0u) return false; if (n != ~0u) --n; return true; }
    void gpu(unsigned speed)
    {
        for (unsigned i = 0; i < speed && !q.empty(); ++i)
        {
            const entry e = q.front(); q.pop_front();
            if (e.list) --pending_on[e.alloc]; else if (e.v > done_v) done_v = e.v;
        }
    }
    // G
    unsigned long long completed() { return is_removed ? REMOVED : done_v; }
    bool has_event() { return event; }
    int register_wait(unsigned long long) { if (!event) ++null_waits; return take(fail_register) ? -1 : 0; }
    void wait(unsigned) { ++waits; }   // the fake GPU does not move during the wait
    int reset(unsigned p)
    {
        if (take(fail_reset)) return -1;
        if (pending_on[p] != 0u) ++violations;
        cur = p; closed_ok = false;
        return 0;
    }
    void record() {}
    int close() { if (take(fail_close)) { closed_ok = false; return -1; } closed_ok = true; return 0; }
    void execute()
    {
        if (!closed_ok) ++exec_unclosed;
        ++executes; ++pending_on[cur];
        q.push_back({ true, cur, 0 });
        closed_ok = false;
    }
    int signal(unsigned long long v)
    {
        if (is_removed) return (int)0x887A0005;   // DXGI_ERROR_DEVICE_REMOVED
        if (take(fail_signal)) return -1;
        q.push_back({ false, 0, v });
        if (v > max_signalled) max_signalled = v;
        return 0;
    }
    bool removed() { return is_removed; }
};

// Run `frames` frames, GPU speed per frame; returns how many executed.
static unsigned frames(ring &r, fake &g, int n, unsigned speed, std::vector<step> *log = nullptr)
{
    unsigned ex = 0;
    for (int i = 0; i < n; ++i)
    {
        const step s = run(r, g, 20u);
        if (log) log->push_back(s);
        if (executed(s)) ++ex;
        g.gpu(speed);
    }
    return ex;
}

static void test_normal()
{
    ring r; fake g;
    CHECK(frames(r, g, 100, 2) == 100);          // each frame: a list + a signal, both finish
    CHECK(g.violations == 0 && g.exec_unclosed == 0 && r.last == 100 && !r.off);
    // a GPU one frame behind (finishes 1 entry a frame): allocators alternate, never reset in use
    ring r2; fake g2;
    frames(r2, g2, 200, 1);
    CHECK(g2.violations == 0 && g2.exec_unclosed == 0 && !r2.off);
    CHECK(g2.waits > 0);                          // it did have to wait sometimes
}

static void test_signal_failure()
{
    // LR110: value advanced on failure -> every frame after waited for a value never signalled.
    ring r; fake g;
    frames(r, g, 10, 2);
    g.fail_signal = 1;
    std::vector<step> log;
    frames(r, g, 20, 2, &log);
    CHECK(log[0] == step::signal_failed);         // the list DID run - state tracking follows it
    CHECK(executed(log[0]));
    CHECK(log[1] == step::done);                  // next frame: the bare-signal recovery, then a normal list
    CHECK(g.violations == 0 && !r.off && !r.any_unknown());
    CHECK(r.last == g.max_signalled);             // the counter is exactly what was signalled
    for (size_t i = 1; i < log.size(); ++i) CHECK(log[i] == step::done);   // no stall after recovery
    // failing twice in a row on a stalled GPU: never resets the held allocator
    ring r3; fake g3;
    frames(r3, g3, 4, 2);
    g3.fail_signal = 2;
    frames(r3, g3, 2, 0);                         // stalled: both lists pending, both unknown
    CHECK(g3.violations == 0);
    frames(r3, g3, 1, 0);                         // recovery signal works now, GPU still stalled
    CHECK(g3.violations == 0);
    frames(r3, g3, 10, 3);
    CHECK(g3.violations == 0 && !r3.off);
}

static void test_signal_always_fails()
{
    ring r; fake g;
    frames(r, g, 5, 2);
    g.fail_signal = ~0u;
    std::vector<step> log;
    frames(r, g, 10, 2, &log);
    CHECK(r.off);                                 // stops after MAX_FAILS
    CHECK(g.violations == 0);
    unsigned failed_n = 0;
    for (step s : log) if (s == step::signal_failed || s == step::recover_failed) ++failed_n;
    CHECK(failed_n == MAX_FAILS);
    CHECK(log.back() == step::off);
    CHECK(!may_free(r, true, false));             // an unknown list: teardown keeps the objects
    CHECK(may_free(r, false, true));              // unless the device is gone
}

static void test_close_failure()
{
    ring r; fake g;
    frames(r, g, 10, 2);
    const unsigned ex0 = g.executes;
    g.fail_close = 1;
    std::vector<step> log;
    frames(r, g, 5, 2, &log);
    CHECK(log[0] == step::close_failed && !executed(log[0]));
    CHECK(g.exec_unclosed == 0);                  // never executed
    CHECK(g.executes == ex0 + 4);                 // the other four ran
    CHECK(g.violations == 0 && !r.off && r.last == g.max_signalled);
    // three failed Closes in a row: off
    ring r2; fake g2;
    g2.fail_close = ~0u;
    frames(r2, g2, 6, 2);
    CHECK(r2.off && g2.executes == 0 && g2.exec_unclosed == 0);
    // LR110's parity flip: a failed Close / Reset must not shift which allocator is "free"
    ring r3; fake g3;
    frames(r3, g3, 3, 2);
    g3.fail_reset = 1;
    frames(r3, g3, 2, 0);                         // reset failed, GPU stalled for two frames
    frames(r3, g3, 6, 1);                         // slow GPU afterwards
    CHECK(g3.violations == 0);
}

static void test_events()
{
    // no completion event (CreateEventW failed): never registers a wait - a NULL event blocks forever
    ring r; fake g; g.event = false;
    frames(r, g, 50, 1);
    CHECK(g.null_waits == 0 && g.waits == 0 && g.violations == 0);
    // registration fails: no wait on an unregistered event, still never resets in use
    ring r2; fake g2; g2.fail_register = ~0u;
    std::vector<step> log;
    frames(r2, g2, 50, 1, &log);
    CHECK(g2.waits == 0 && g2.violations == 0 && !r2.off);
    bool busy = false; for (step s : log) busy |= (s == step::busy);
    CHECK(busy);                                  // it skips instead
}

static void test_removed()
{
    ring r; fake g;
    frames(r, g, 10, 2);
    g.is_removed = true;
    std::vector<step> log;
    frames(r, g, 3, 2, &log);
    CHECK(log[0] == step::off && r.off && g.violations == 0);
    CHECK(may_free(r, false, true));
    // removed while a list's signal had failed: still freeable (nothing runs on a removed device)
    ring r2; fake g2;
    frames(r2, g2, 3, 2);
    g2.fail_signal = 1;
    frames(r2, g2, 1, 0);
    g2.is_removed = true;
    CHECK(run(r2, g2, 20u) == step::off);
    CHECK(may_free(r2, false, true) && !may_free(r2, true, false));
}

static void test_cycles()
{
    // repeated build / teardown: a fresh ring each time (build_objects makes new
    // objects), teardown frees only what is proven
    for (int cycle = 0; cycle < 200; ++cycle)
    {
        ring r; fake g;
        const unsigned speed = (unsigned)(cycle % 3);   // 0 stalled, 1 slow, 2 normal
        if (cycle % 7 == 3) g.fail_signal = 1;
        if (cycle % 11 == 5) g.fail_close = 1;
        frames(r, g, 30, speed);
        CHECK(g.violations == 0 && g.exec_unclosed == 0);
        // teardown: drain to drain_value (simulated: the GPU gets 1000 entries' time unless stalled)
        g.gpu(speed == 0u ? 0u : 1000u);
        const bool drained = g.completed() >= drain_value(r);
        const bool ok = may_free(r, drained, false);
        if (speed == 0u && r.last > 0u) CHECK(!ok);   // stalled: never freed under the GPU
        if (ok) CHECK(g.pending_on[0] == 0u && g.pending_on[1] == 0u);   // freed only when nothing is pending
    }
}

// LR110's sequence, as it was (mvec_extract.cpp lines 619-655), on the same
// fake queue - so the test shows the defects are real, not just that the new
// code passes. Returns true when it executed.
struct lr110 { unsigned long long v = 0; unsigned parity = 0; };
static bool lr110_frame(lr110 &o, fake &g)
{
    if (o.v >= 2 && g.completed() < o.v - 1)
    {
        g.register_wait(o.v - 1); g.wait(20);
        if (g.completed() < o.v - 1) return false;
    }
    const unsigned al = o.parity; o.parity ^= 1u;
    if (g.reset(al) < 0) return false;
    g.record();
    g.close();               // unchecked
    g.closed_ok = true;      // ...and executed regardless (the fake would count it)
    g.execute();
    g.signal(++o.v);         // advanced whether or not it worked
    return true;
}

static void test_lr110_defects()
{
    // ONE failed Signal: LR110 recovers - the next (higher) value covers it (in-order queue)
    {
        lr110 o; fake g;
        for (int i = 0; i < 5; ++i) { lr110_frame(o, g); g.gpu(2); }
        g.fail_signal = 1;
        lr110_frame(o, g); g.gpu(2);
        const unsigned e0 = g.executes;
        for (int i = 0; i < 10; ++i) { lr110_frame(o, g); g.gpu(2); }
        CHECK(g.executes == e0 + 10 && g.violations == 0);
        // ...but it was the LAST frame before teardown: the drain waits for a value never signalled
        lr110 o2; fake g2;
        for (int i = 0; i < 5; ++i) { lr110_frame(o2, g2); g2.gpu(2); }
        g2.fail_signal = 1;
        lr110_frame(o2, g2); g2.gpu(1000);
        CHECK(g2.completed() < o2.v);                    // 2 s timeout, objects leaked, a false warning
    }
    // Signal failing on and on (no removal - e.g. out of memory): every frame waits 20 ms, nothing runs
    {
        lr110 o; fake g;
        for (int i = 0; i < 5; ++i) { lr110_frame(o, g); g.gpu(2); }
        g.fail_signal = ~0u;
        for (int i = 0; i < 3; ++i) { lr110_frame(o, g); g.gpu(2); }
        const unsigned w0 = g.waits, e0 = g.executes;
        for (int i = 0; i < 50; ++i) { lr110_frame(o, g); g.gpu(2); }
        CHECK(g.waits - w0 == 50 && g.executes == e0);   // 50 frames x 20 ms on the game's render thread
    }
    // a failed Reset flips the parity: a slow GPU then has an allocator reset while its list runs
    {
        lr110 o; fake g;
        for (int i = 0; i < 4; ++i) { lr110_frame(o, g); g.gpu(1); }
        g.fail_reset = 1;
        lr110_frame(o, g); g.gpu(0);   // the GPU has not finished the newest list yet
        lr110_frame(o, g); g.gpu(1);
        CHECK(g.violations > 0);       // the allocator of the newest list was reset under it
    }
    // a failed Close: executed anyway (same parity problem as a failed Reset)
    {
        lr110 o; fake g;
        g.fail_close = 1;
        lr110_frame(o, g);
        CHECK(g.executes == 1);   // the list whose Close failed reached the queue
    }
}

// ---- LR115: the virtual target and its dependents, one owner ----
// A model of mvec_extract's builds on the game's in-order queue: each build
// (objects + the target they write) has its own fence. The flow below is the
// one mvec_extract.cpp runs: mvsync::run per frame, release_objects' drain +
// keeper.release, keeper.poll and graveyard.reap every frame.
namespace own
{
struct entry { bool list; int build; unsigned long long v; };
struct world
{
    std::deque<entry> q;
    std::vector<unsigned long long> done;     // per build: fence completed value
    std::vector<unsigned> pending;            // per build: lists not yet run
    std::vector<bool> deps_alive, target_alive, target_in_grave;
    bool removed = false;
    unsigned violations = 0;                  // a resource gone while its build's lists may still run
    unsigned long long frame = 0;
    void gpu(unsigned n)
    {
        for (unsigned i = 0; i < n && !q.empty(); ++i)
        {
            const entry e = q.front(); q.pop_front();
            if (e.list) --pending[e.build]; else if (e.v > done[e.build]) done[e.build] = e.v;
        }
    }
    int new_build()
    {
        done.push_back(0); pending.push_back(0);
        deps_alive.push_back(true); target_alive.push_back(true); target_in_grave.push_back(false);
        return (int)done.size() - 1;
    }
    void check()
    {
        for (size_t b = 0; b < pending.size(); ++b)
            if (pending[b] != 0u && !removed && (!deps_alive[b] || !target_alive[b])) ++violations;
    }
};
// mvsync::run's G for one build
struct ops
{
    world *w; int b;
    unsigned fail_signal = 0;
    unsigned long long completed() { return w->removed ? REMOVED : w->done[(size_t)b]; }
    bool has_event() { return true; }
    int register_wait(unsigned long long) { return 0; }
    void wait(unsigned) {}
    int reset(unsigned) { return 0; }
    void record() {}
    int close() { return 0; }
    void execute() { ++w->pending[(size_t)b]; w->q.push_back({ true, b, 0 }); }
    int signal(unsigned long long v)
    {
        if (w->removed) return (int)0x887A0005;
        if (fail_signal) { if (fail_signal != ~0u) --fail_signal; return -1; }
        w->q.push_back({ false, b, v }); return 0;
    }
    bool removed() { return w->removed; }
};
struct extractor
{
    world w;
    keeper<int> kp;
    graveyard<int> gy;
    int cur = -1;
    ring r;
    ops o{ &w, -1 };
    unsigned destroyed_early = 0;   // the grave destroyed a target whose build may still run
    void build() { cur = w.new_build(); r = ring{}; o = ops{ &w, cur }; }
    void free_bundle(int b, bool shutdown)
    {
        if (w.pending[(size_t)b] != 0u && !w.removed) ++w.violations;   // freeing under the GPU
        w.deps_alive[(size_t)b] = false;
        if (shutdown) w.target_alive[(size_t)b] = false;                    // destroyed at once, as before
        else { w.target_in_grave[(size_t)b] = true; gy.bury(b, w.frame, 8ull); }
    }
    void frame(unsigned gpu_speed)
    {
        ++w.frame;
        gy.reap(w.frame, false, [&](int b) {
            if (w.pending[(size_t)b] != 0u && !w.removed) ++destroyed_early;
            w.target_alive[(size_t)b] = false; w.target_in_grave[(size_t)b] = false; });
        kp.poll([&](int b) { return w.removed ? REMOVED : w.done[(size_t)b]; },
                [&](int) { return w.removed; },
                [&](int b) { free_bundle(b, false); });
        if (cur >= 0) (void)run(r, o, 20u);
        w.gpu(gpu_speed);
        w.check();
    }
    // release_objects: the bounded drain, then one owner for objects + target
    bool release(bool shutdown, unsigned gpu_during_drain)
    {
        if (cur < 0) return true;
        w.gpu(gpu_during_drain);
        const bool drained = w.removed || w.done[(size_t)cur] >= r.last;
        const bool proven = may_free(r, drained, w.removed);
        const int b = cur;
        const bool freed = kp.release(b, proven, hold_of(r), [&](int x) { free_bundle(x, shutdown); });
        cur = -1;
        w.check();
        return freed;
    }
    void shutdown(unsigned gpu_during_drain)
    {
        (void)release(true, gpu_during_drain);
        kp.poll([&](int b) { return w.removed ? REMOVED : w.done[(size_t)b]; },
                [&](int) { return w.removed; },
                [&](int b) { free_bundle(b, true); });
        gy.reap(w.frame, true, [&](int b) { w.target_alive[(size_t)b] = false; });   // as before
        w.check();
    }
};
} // namespace own

static void test_ownership()
{
    using own::extractor;
    // 1. shutdown with an unresolved fence timeout: GPU stalled, lists pending
    {
        extractor x; x.build();
        for (int i = 0; i < 10; ++i) x.frame(2);
        for (int i = 0; i < 2; ++i) x.frame(0);         // stalled: two lists queued
        x.shutdown(0);                                    // the 2 s drain sees nothing finish
        CHECK(x.w.pending[0] > 0u);
        CHECK(x.w.deps_alive[0] && x.w.target_alive[0]); // kept together
        CHECK(x.kp.kept.size() == 1u && x.w.violations == 0u);
    }
    // 2. a failed Signal, then shutdown: the GPU finishes everything, but no value covers the list
    {
        extractor x; x.build();
        for (int i = 0; i < 6; ++i) x.frame(2);
        x.o.fail_signal = 1;
        x.frame(0);                                       // the list runs, its Signal fails
        x.shutdown(100);                                  // the GPU drains the queue during the wait
        CHECK(x.w.pending[0] == 0u);                      // it did finish - but nothing PROVES it
        CHECK(x.w.deps_alive[0] && x.w.target_alive[0] && x.kp.kept.size() == 1u);
        CHECK(x.w.violations == 0u);
        // device removal later: freed
        x.w.removed = true;
        x.frame(0);
        CHECK(!x.w.deps_alive[0] && x.kp.kept.empty());
    }
    // 3. resolution change with pending GPU work: kept (not buried), freed once the fence passes,
    //    then the target waits its 8 frames - never destroyed while a list may run
    {
        extractor x; x.build();
        for (int i = 0; i < 8; ++i) x.frame(2);
        for (int i = 0; i < 3; ++i) x.frame(0);         // stalled
        CHECK(!x.release(false, 0));                      // reset_to: nothing proven
        CHECK(x.w.deps_alive[0] && x.w.target_alive[0] && !x.w.target_in_grave[0]);
        x.build();                                        // the new size's objects
        for (int i = 0; i < 3; ++i) x.frame(0);         // still stalled: old bundle kept
        CHECK(x.w.deps_alive[0] && x.w.target_alive[0]);
        for (int i = 0; i < 40; ++i) x.frame(3);        // the GPU catches up
        CHECK(!x.w.deps_alive[0] && !x.w.target_alive[0] && x.kp.kept.empty());
        CHECK(x.w.violations == 0u && x.destroyed_early == 0u);
        CHECK(x.w.deps_alive[1] && x.w.target_alive[1]);   // the new build untouched
    }
    // 3b. the same change with the GPU caught up: freed at once, target to the grave for 8 frames
    {
        extractor x; x.build();
        for (int i = 0; i < 8; ++i) x.frame(2);
        CHECK(x.release(false, 100));
        CHECK(!x.w.deps_alive[0] && x.w.target_alive[0] && x.w.target_in_grave[0]);
        x.build();
        for (int i = 0; i < 7; ++i) x.frame(2);
        CHECK(x.w.target_alive[0]);                       // not before its 8 frames
        for (int i = 0; i < 2; ++i) x.frame(2);
        CHECK(!x.w.target_alive[0]);
    }
    // 4. device removal with work pending: nothing can run any more - freed at release
    {
        extractor x; x.build();
        for (int i = 0; i < 5; ++i) x.frame(2);
        for (int i = 0; i < 2; ++i) x.frame(0);
        x.w.removed = true;
        CHECK(x.release(false, 0));
        CHECK(!x.w.deps_alive[0] && x.kp.kept.empty());
    }
    // 5. the grave never destroys early, however many wait (LR114 destroyed the oldest when 4 were full)
    {
        graveyard<int> g;
        for (int i = 0; i < 10; ++i) g.bury(i, 100ull, 8ull);
        unsigned n = 0;
        n += g.reap(107ull, false, [](int) {});
        CHECK(n == 0u && g.v.size() == 10u);
        n += g.reap(108ull, false, [](int) {});
        CHECK(n == 10u && g.v.empty());
    }
    // 6. many resets under a slow GPU: every bundle freed only when proven, targets never early
    {
        extractor x; x.build();
        for (int cycle = 0; cycle < 50; ++cycle)
        {
            for (int i = 0; i < 4; ++i) x.frame((unsigned)(cycle % 3));
            (void)x.release(false, (unsigned)(cycle % 2));
            x.build();
        }
        for (int i = 0; i < 300; ++i) x.frame(4);
        x.shutdown(1000);
        CHECK(x.w.violations == 0u && x.destroyed_early == 0u);
        CHECK(x.kp.kept.empty());
        for (size_t b = 0; b < x.w.pending.size(); ++b) CHECK(!x.w.deps_alive[b] && !x.w.target_alive[b]);
    }
    // what LR114 did, on case 1: the target destroyed at shutdown with its list still queued
    {
        own::world w; const int b = w.new_build(); ring r; own::ops o{ &w, b };
        for (int i = 0; i < 10; ++i) { (void)run(r, o, 20u); w.gpu(2); }
        for (int i = 0; i < 2; ++i) (void)run(r, o, 20u);
        const bool drained = w.done[0] >= r.last;
        CHECK(!may_free(r, drained, false));            // the objects were kept (LR100) ...
        w.target_alive[0] = false;                       // ... but shutdown() destroyed the target anyway
        w.check();
        CHECK(w.violations > 0u);
    }
}

int main()
{
    test_ownership();
    test_lr110_defects();
    test_normal();
    test_signal_failure();
    test_signal_always_fails();
    test_close_failure();
    test_events();
    test_removed();
    test_cycles();
    std::printf("mvec_sync_test: %d passed, %d failed\n", g_n - g_fail, g_fail);
    return g_fail == 0 ? 0 : 1;
}
