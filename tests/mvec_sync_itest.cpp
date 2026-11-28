// mvec_sync_itest.cpp - LR111. Windows-only integration test: the motion-vector
// extractor's per-frame submit sequence (src/mvec_sync.hpp - the code
// mvec_extract.cpp runs) on a real D3D12 device (WARP): a real queue, a real
// fence and completion event, two real allocators and a real command list.
// The GPU is held back with a gate fence the queue waits on, failures are
// injected around the real calls, and the device is really removed at the end.
//
//   1. normal frames, GPU keeping up            -> every frame runs
//   2. GPU stalled                              -> bounded waits, "busy", no
//                                                  allocator reset under the GPU
//   3. a failed Signal (after a real Execute)   -> held, covered next frame
//   4. a failed Close                           -> never executed
//   5. a failed event registration / no event   -> no wait, never blocks
//   6. 3 failures in a row                      -> stops for this target
//   7. repeated build / teardown cycles         -> fresh objects each time,
//                                                  freed only when proven
//   8. device removed (ID3D12Device5::RemoveDevice) -> stops; teardown frees
//   9. LR115 ownership: the target and the pass's objects are kept TOGETHER
//      while the GPU may still run the list (stalled queue at release, a
//      failed Signal), and freed together once the fence passes - checked
//      by the target's reference count
//
// Exit code 0 = all passed. Prints "SKIP" and exits 0 without a WARP device.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstdio>
#include "gpu_safety_d3d12.hpp"
#include "mvec_sync.hpp"

using namespace mgpu::mvsync;
static int g_n = 0, g_fail = 0;
#define CHECK(x) do { ++g_n; if (!(x)) { ++g_fail; std::printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)

template <class T> static void rel(T *&p) { if (p) { p->Release(); p = nullptr; } }

// One "target": what build_objects makes for the pass.
struct objs
{
    ID3D12CommandAllocator *al[2] = {};
    ID3D12GraphicsCommandList *cl = nullptr;
    ID3D12Fence *fence = nullptr;
    HANDLE ev = nullptr;
    bool make(ID3D12Device *dev)
    {
        for (int i = 0; i < 2; ++i)
            if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&al[i]))) return false;
        if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al[0], nullptr, __uuidof(ID3D12GraphicsCommandList), (void **)&cl))) return false;
        if (FAILED(cl->Close())) return false;
        if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fence))) return false;
        ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return ev != nullptr;
    }
    void free_all()
    {
        rel(cl); rel(al[0]); rel(al[1]); rel(fence);
        if (ev) { CloseHandle(ev); ev = nullptr; }
    }
};

// The G of mvsync::run, as mvec_extract.cpp's gpu_ops, plus fault switches
// and an independent check of the allocator rule on the REAL fence.
struct ops
{
    ID3D12Device *dev; ID3D12CommandQueue *q; objs *o;
    bool event_ok = true;
    unsigned fail_signal = 0, fail_close = 0, fail_register = 0;   // fail the next N (~0u = always)
    unsigned long long exec_v[2] = { 0, 0 };   // test's own record: the value the GPU must pass before allocator p is free
    bool pending_unknown[2] = { false, false };
    unsigned long long last_ok = 0;
    unsigned violations = 0, executes = 0, waits = 0, exec_after_failed_close = 0;
    unsigned cur = 0;
    bool closed_ok = false;
    static bool take(unsigned &n) { if (n == 0u) return false; if (n != ~0u) --n; return true; }

    unsigned long long completed() { return o->fence->GetCompletedValue(); }
    bool has_event() { return event_ok && o->ev != nullptr; }
    int register_wait(unsigned long long v)
    {
        if (take(fail_register)) return (int)E_OUTOFMEMORY;
        ResetEvent(o->ev);
        return (int)o->fence->SetEventOnCompletion(v, o->ev);
    }
    void wait(unsigned ms) { ++waits; (void)WaitForSingleObject(o->ev, ms); }
    int reset(unsigned p)
    {
        // the rule, checked on the real fence: this allocator's last list is finished
        const unsigned long long c = completed();
        if (c != ~0ull && (pending_unknown[p] || c < exec_v[p])) ++violations;
        HRESULT hr = o->al[p]->Reset();
        if (SUCCEEDED(hr)) hr = o->cl->Reset(o->al[p], nullptr);
        cur = p; closed_ok = false;
        return (int)hr;
    }
    void record() { /* an empty list is a valid list; the sequence is what is tested */ }
    int close()
    {
        const HRESULT hr = o->cl->Close();   // always really closed, so the list stays usable
        if (take(fail_close)) { closed_ok = false; return (int)E_FAIL; }
        closed_ok = SUCCEEDED(hr);
        return (int)hr;
    }
    void execute()
    {
        if (!closed_ok) ++exec_after_failed_close;
        ID3D12CommandList *l[1] = { o->cl };
        q->ExecuteCommandLists(1, l);
        ++executes;
        pending_unknown[cur] = true;   // until a Signal after it succeeds
    }
    int signal(unsigned long long v)
    {
        if (take(fail_signal)) return (int)E_FAIL;   // as if the Signal failed: the list ran, no value covers it
        const HRESULT hr = q->Signal(o->fence, v);
        if (SUCCEEDED(hr))
        {
            last_ok = v;
            for (int p = 0; p < 2; ++p) if (pending_unknown[p]) { pending_unknown[p] = false; exec_v[p] = v; }
        }
        return (int)hr;
    }
    bool removed() { return FAILED(dev->GetDeviceRemovedReason()); }
};

int main()
{
    IDXGIFactory4 *fac = nullptr; IDXGIAdapter *warp = nullptr; ID3D12Device *dev = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory4), (void **)&fac)) ||
        FAILED(fac->EnumWarpAdapter(__uuidof(IDXGIAdapter), (void **)&warp)) ||
        FAILED(D3D12CreateDevice(warp, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&dev)))
    {
        std::printf("mvec_sync_itest: SKIP (no D3D12 WARP device)\n");
        rel(warp); rel(fac); return 0;
    }
    D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue *q = nullptr; ID3D12Fence *gate = nullptr;
    CHECK(SUCCEEDED(dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&q)));
    CHECK(SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&gate)));
    if (!q || !gate) { std::printf("mvec_sync_itest: setup failed\n"); return 1; }
    unsigned long long gate_v = 0;
    auto stall = [&]() { CHECK(SUCCEEDED(q->Wait(gate, gate_v + 1))); };   // the queue stops here...
    auto release = [&]() { ++gate_v; CHECK(SUCCEEDED(gate->Signal(gate_v))); };   // ...until this
    auto settle = [&](objs &o, unsigned long long v) {   // let the GPU reach v (bounded)
        for (int i = 0; i < 2000 && o.fence->GetCompletedValue() < v; ++i) Sleep(1);
    };

    // 7 (and every case inside it): fresh objects each cycle, as build_objects does
    for (int cycle = 0; cycle < 20; ++cycle)
    {
        objs o; CHECK(o.make(dev));
        ring r;
        ops g{ dev, q, &o };

        // 1. normal frames
        for (int i = 0; i < 20; ++i) { CHECK(run(r, g, 20u) == step::done); settle(o, r.last); }
        CHECK(r.last == 20 && !r.off);

        // 2. stalled GPU: each frame bounded, never resets in use
        stall();
        unsigned busy = 0;
        const DWORD t0 = GetTickCount();
        for (int i = 0; i < 10; ++i) if (run(r, g, 20u) == step::busy) ++busy;
        CHECK(GetTickCount() - t0 < 1000);        // 10 frames, at most 20 ms each (+ slack)
        CHECK(busy >= 8);                          // the first two allocators run out, then it skips
        release(); settle(o, r.last);

        // 3. a failed Signal after a real Execute: held, then covered
        g.fail_signal = 1;
        CHECK(run(r, g, 20u) == step::signal_failed);
        CHECK(r.any_unknown());
        CHECK(run(r, g, 20u) == step::done);       // the covering Signal, then a normal list
        CHECK(!r.any_unknown());
        settle(o, r.last);

        // 4. a failed Close: never executed
        const unsigned ex0 = g.executes;
        g.fail_close = 1;
        CHECK(run(r, g, 20u) == step::close_failed);
        CHECK(g.executes == ex0 && g.exec_after_failed_close == 0);
        CHECK(run(r, g, 20u) == step::done);
        settle(o, r.last);

        // 5. registration fails / no event, GPU stalled: no wait, and never a blocking call
        stall();
        CHECK(run(r, g, 20u) == step::done);       // one more list queues behind the gate
        g.fail_register = ~0u;
        const unsigned w0 = g.waits;
        const DWORD t1 = GetTickCount();
        for (int i = 0; i < 5; ++i) (void)run(r, g, 20u);
        g.event_ok = false;
        g.fail_register = 0;
        for (int i = 0; i < 5; ++i) (void)run(r, g, 20u);
        CHECK(g.waits == w0);                      // never waited on an unregistered / missing event
        CHECK(GetTickCount() - t1 < 500);          // and nothing blocked (a NULL event would have)
        g.event_ok = true;
        release(); settle(o, r.last);

        CHECK(g.violations == 0);                  // the rule held on the real fence throughout

        // teardown, as release_objects: drain to the last signalled value, free only if proven
        const mgpu::gpusafe::drain_r dr = mgpu::gpusafe::drain_fence_self(o.fence, drain_value(r), 2000, 0);
        CHECK(dr.drained && may_free(r, dr.drained, dr.removed));
        if (may_free(r, dr.drained, dr.removed)) o.free_all();
    }

    // 9. LR115 - one owner for the objects and the target (a real buffer stands in for it)
    {
        struct bnd { objs *o; ID3D12Resource *target; };
        auto refs = [](ID3D12Resource *r) { const ULONG c = r->AddRef(); r->Release(); return c - 1u; };
        unsigned freed = 0;
        auto free_b = [&](const bnd &b) { b.o->free_all(); b.target->Release(); ++freed; };
        keeper<bnd> kp;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = 65536; rd.Height = 1;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        // a) stalled at release (the 2 s drain times out): kept together, freed when the fence passes
        {
            objs *o = new objs; CHECK(o->make(dev));
            ID3D12Resource *t = nullptr;
            CHECK(SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON,
                                                         nullptr, __uuidof(ID3D12Resource), (void **)&t)));
            t->AddRef();   // the test's own probe reference
            ring r; ops g{ dev, q, o };
            for (int i = 0; i < 3; ++i) { (void)run(r, g, 20u); settle(*o, r.last); }
            stall();
            CHECK(run(r, g, 20u) == step::done);                 // queued behind the gate
            const mgpu::gpusafe::drain_r dr = mgpu::gpusafe::drain_fence_self(o->fence, drain_value(r), 100, 0);
            CHECK(!dr.drained);
            CHECK(!kp.release(bnd{ o, t }, may_free(r, dr.drained, dr.removed), hold_of(r), free_b));
            CHECK(refs(t) == 2u && o->fence != nullptr && o->al[0] != nullptr);   // target + objects alive together
            auto done = [](const bnd &b) { return b.o->fence->GetCompletedValue(); };
            auto gone = [](const bnd &) { return false; };
            CHECK(kp.poll(done, gone, free_b) == 0u);             // still stalled: nothing freed, no wait
            CHECK(refs(t) == 2u);
            release();
            for (int i = 0; i < 2000 && o->fence->GetCompletedValue() < r.last; ++i) Sleep(1);
            CHECK(kp.poll(done, gone, free_b) == 1u);             // the fence passed: freed together
            CHECK(refs(t) == 1u && kp.kept.empty());
            t->Release();
            delete o;
        }
        // b) a failed Signal: the GPU finishes, but nothing proves it - kept until the device is gone
        {
            objs *o = new objs; CHECK(o->make(dev));
            ID3D12Resource *t = nullptr;
            CHECK(SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON,
                                                         nullptr, __uuidof(ID3D12Resource), (void **)&t)));
            t->AddRef();
            ring r; ops g{ dev, q, o };
            for (int i = 0; i < 3; ++i) { (void)run(r, g, 20u); settle(*o, r.last); }
            g.fail_signal = 1;
            CHECK(run(r, g, 20u) == step::signal_failed);
            const mgpu::gpusafe::drain_r dr = mgpu::gpusafe::drain_fence_self(o->fence, drain_value(r), 500, 0);
            CHECK(dr.drained);                                       // the last SIGNALLED value passed...
            CHECK(!kp.release(bnd{ o, t }, may_free(r, dr.drained, dr.removed), hold_of(r), free_b));   // ...not proof
            Sleep(50);
            CHECK(kp.poll([](const bnd &b) { return b.o->fence->GetCompletedValue(); }, [](const bnd &) { return false; }, free_b) == 0u);
            CHECK(refs(t) == 2u && o->fence != nullptr);
            CHECK(kp.poll([](const bnd &b) { return b.o->fence->GetCompletedValue(); }, [](const bnd &) { return true; }, free_b) == 1u);
            CHECK(refs(t) == 1u);                                    // freed once the device is (said to be) gone
            t->Release();
            delete o;
        }
        CHECK(freed == 2u);
    }

    // 6. three failures in a row: off for this target; an unknown list keeps the objects
    {
        objs o; CHECK(o.make(dev));
        ring r; ops g{ dev, q, &o };
        for (int i = 0; i < 3; ++i) { CHECK(run(r, g, 20u) == step::done); settle(o, r.last); }
        g.fail_signal = ~0u;
        for (int i = 0; i < 6; ++i) (void)run(r, g, 20u);
        CHECK(r.off && g.violations == 0);
        const mgpu::gpusafe::drain_r dr = mgpu::gpusafe::drain_fence_self(o.fence, drain_value(r), 500, 0);
        CHECK(!may_free(r, dr.drained, dr.removed));   // a list ran that no Signal covers: kept
        // (deliberately leaked here, as the bridge would)
    }

    // 8. device removed: the pass stops, teardown frees
    {
        objs o; CHECK(o.make(dev));
        ring r; ops g{ dev, q, &o };
        for (int i = 0; i < 3; ++i) { CHECK(run(r, g, 20u) == step::done); settle(o, r.last); }
        ID3D12Device5 *d5 = nullptr;
        if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12Device5), (void **)&d5)) && d5 != nullptr)
        {
            d5->RemoveDevice();
            d5->Release();
            for (int i = 0; i < 500 && o.fence->GetCompletedValue() != ~0ull; ++i) Sleep(1);
            CHECK(run(r, g, 20u) == step::off && r.off);
            const mgpu::gpusafe::drain_r dr = mgpu::gpusafe::drain_fence_self(o.fence, drain_value(r) + 100, 100, 0);
            CHECK(dr.removed && may_free(r, dr.drained, dr.removed));
            o.free_all();
        }
        else std::printf("  (ID3D12Device5 not available: device-removal case skipped)\n");
    }

    rel(gate); rel(q); rel(dev); rel(warp); rel(fac);
    std::printf("mvec_sync_itest: %d passed, %d failed\n", g_n - g_fail, g_fail);
    return g_fail == 0 ? 0 : 1;
}
