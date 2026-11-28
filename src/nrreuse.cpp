// MGPU Bridge - NE1 neural rendering on 1 of every N real frames (NrInterval;
// 1 = every frame, the default). See nrreuse.hpp for where it runs and the
// contract it keeps; which frames reuse is src/nr_interval.hpp. keep(),
// warp(), note() and release() run on the bridge thread; the panel functions
// are atomics.

#include "d3dc.hpp"
#include "nrreuse.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

#include "diag.hpp"
#include "mgpu_ini_parser.hpp"

namespace mgpu::nrreuse
{
namespace
{
std::atomic<int>  g_n{-1};                 // -1: not read from mgpu.ini yet
std::atomic<bool> g_fresh{false};          // the next frame must be neural
std::atomic<int>  g_hold{-1};               // LR109 NE2: NrPaceHold, -1 = not read yet

// panel snapshot (written on the bridge thread)
std::atomic<bool>  a_active{false}, a_failed{false};
std::atomic<float> a_gpu_ms{0.0f}, a_off{0.0f}, a_dep{0.0f}, a_reused_pct{0.0f};
std::atomic<unsigned long long> a_neural{0}, a_reused{0};
std::atomic<unsigned> a_cuts{0};

// ---- GPU objects (bridge thread) ----
ID3D12Device         *g_dev  = nullptr;   // borrowed
ID3D12RootSignature  *g_rs   = nullptr;
ID3D12PipelineState  *g_pso  = nullptr;
ID3D12DescriptorHeap *g_heap = nullptr;
UINT                  g_inc  = 0;
ID3D12Resource *g_hist = nullptr;         // the kept neural frame (same desc as the output), rests NON_PIXEL_SHADER_RESOURCE
ID3D12Resource *g_hdep = nullptr;         // its depth (same desc as the stream's depth), rests NON_PIXEL_SHADER_RESOURCE
ID3D12Resource *g_stat = nullptr;         // 4 uints, DEFAULT, rests COPY_DEST
ID3D12Resource *g_zero = nullptr;         // zero bytes, UPLOAD
ID3D12Resource *g_rb   = nullptr;         // READBACK, kSlots x kStride
ID3D12QueryHeap *g_qh  = nullptr;         // 2 timestamps per slot
const unsigned char *g_rb_map = nullptr;
std::vector<ID3D12Resource *> g_retired;  // replaced copies the GPU may still read: freed at release()

const unsigned kSlots = 4;
const unsigned kStride = 64;
const UINT     kDescPerSet = 7;           // t0..t4, u0..u1

unsigned g_w = 0, g_h = 0;
DXGI_FORMAT g_fmt = DXGI_FORMAT_UNKNOWN;
unsigned long long g_kept_frame = 0;      // 0: nothing kept
bool     g_hdep_ok = false;               // the kept depth belongs to the kept frame
unsigned g_hd_w = 0, g_hd_h = 0;
DXGI_FORMAT g_hd_fmt = DXGI_FORMAT_UNKNOWN;
bool     g_off_this_arm = false;
bool     g_said_on = false;
double   g_ts_freq = 0.0;

// LR108: the fence value of the last list that used each descriptor set.
unsigned long long g_set_fv[2] = { 0, 0 };
unsigned long long g_set_busy = 0;   // warps refused because their set was still in use
struct pend { bool used; unsigned long long fv; };
pend     g_pend[kSlots] = {};
unsigned g_slot = 0;

// report window
unsigned long long w_neural = 0, w_reused = 0, w_px = 0, w_off = 0, w_dep = 0;
unsigned long long w_why[9] = {};
double   w_gpu = 0.0;
unsigned w_gpu_n = 0;
ULONGLONG w_t0 = 0;
unsigned g_cuts = 0;
unsigned long long g_neural = 0, g_reused = 0;

typedef HRESULT (WINAPI *pfn_d3dcompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *,
                                         ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT,
                                         ID3DBlob **, ID3DBlob **);

enum : unsigned { F_DEPTH = 1u, F_DINV = 2u, F_FILL = 4u, F_FLOAT = 8u };

const char kHLSL[] =
    "Texture2D<float4> gHist : register(t0);\n"
    "Texture2D<float4> gCur  : register(t1);\n"
    "Texture2D<float2> gMV   : register(t2);\n"
    "Texture2D<float>  gDep  : register(t3);\n"
    "Texture2D<float>  gHDep : register(t4);\n"
    "RWTexture2D<float4> oOut : register(u0);\n"
    "RWByteAddressBuffer oStat : register(u1);\n"
    "SamplerState gLin : register(s0);\n"
    "cbuffer C : register(b0) { uint2 gSz; uint2 gMVsz; uint2 gDsz; uint2 gHDsz; float2 gScale;\n"
    "                           uint gFlags; float gDTol; };\n"
    "groupshared uint gs[3];\n"
    // Catmull-Rom in 5 bilinear taps (as TC1): a bilinear fetch would soften
    // every reused frame against the neural frame next to it.
    "float4 histCR(float2 uv)\n"
    "{\n"
    "  float2 sz = float2(gSz);\n"
    "  float2 pos = uv * sz; float2 t1 = floor(pos - 0.5f) + 0.5f; float2 f = pos - t1;\n"
    "  float2 w0 = f * (-0.5f + f * (1.0f - 0.5f * f));\n"
    "  float2 w1 = 1.0f + f * f * (-2.5f + 1.5f * f);\n"
    "  float2 w2 = f * (0.5f + f * (2.0f - 1.5f * f));\n"
    "  float2 w3 = f * f * (-0.5f + 0.5f * f);\n"
    "  float2 w12 = w1 + w2; float2 o12 = w2 / w12;\n"
    "  float2 c0 = (t1 - 1.0f) / sz, c3 = (t1 + 2.0f) / sz, c12 = (t1 + o12) / sz;\n"
    "  float4 r = gHist.SampleLevel(gLin, float2(c12.x, c0.y), 0) * (w12.x * w0.y)\n"
    "           + gHist.SampleLevel(gLin, float2(c0.x, c12.y), 0) * (w0.x * w12.y)\n"
    "           + gHist.SampleLevel(gLin, float2(c12.x, c12.y), 0) * (w12.x * w12.y)\n"
    "           + gHist.SampleLevel(gLin, float2(c3.x, c12.y), 0) * (w3.x * w12.y)\n"
    "           + gHist.SampleLevel(gLin, float2(c12.x, c3.y), 0) * (w12.x * w3.y);\n"
    "  float ws = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;\n"
    "  return max(r / max(ws, 1e-4f), 0.0f);\n"
    "}\n"
    "float nearness(float d) { return ((gFlags & 2u) != 0u) ? d : 1.0f - d; }\n"
    "[numthreads(8,8,1)]\n"
    "void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)\n"
    "{\n"
    "  if (gi < 3u) gs[gi] = 0u;\n"
    "  GroupMemoryBarrierWithGroupSync();\n"
    "  if (id.x < gSz.x && id.y < gSz.y) {\n"
    "    int2 p = int2(id.xy);\n"
    "    float2 uv = (float2(p) + 0.5f) / float2(gSz);\n"
    "    bool hasd = (gFlags & 1u) != 0u;\n"
    // the foreground's vector at edges (closest depth in 3x3), as FG1 and TC1
    "    int2 mp = clamp(int2(uv * float2(gMVsz)), int2(0, 0), int2(gMVsz) - 1);\n"
    "    int2 best = mp;\n"
    "    float dscx = float(gDsz.x) / float(gMVsz.x), dscy = float(gDsz.y) / float(gMVsz.y);\n"
    "    if (hasd) {\n"
    "      float bd = -1.0f;\n"
    "      [unroll] for (int j = -1; j <= 1; ++j)\n"
    "      [unroll] for (int i = -1; i <= 1; ++i) {\n"
    "        int2 q = clamp(mp + int2(i, j), int2(0, 0), int2(gMVsz) - 1);\n"
    "        int2 dq = clamp(int2((float2(q) + 0.5f) * float2(dscx, dscy)), int2(0, 0), int2(gDsz) - 1);\n"
    "        float nd = nearness(gDep.Load(int3(dq, 0)));\n"
    "        if (nd > bd) { bd = nd; best = q; }\n"
    "      }\n"
    "    }\n"
    "    float2 v = gMV.Load(int3(best, 0)) * gScale / float2(gMVsz);\n"
    "    float2 up = uv + v;\n"
    "    bool off = any(up < 0.0f) || any(up > 1.0f);\n"
    "    bool drej = false;\n"
    "    if (hasd && !off) {\n"
    "      float a = nearness(gDep.Load(int3(clamp(int2(uv * float2(gDsz)), int2(0, 0), int2(gDsz) - 1), 0)));\n"
    "      float b = nearness(gHDep.Load(int3(clamp(int2(up * float2(gHDsz)), int2(0, 0), int2(gHDsz) - 1), 0)));\n"
    "      drej = abs(a - b) > gDTol * max(max(a, b), 1e-6f) + 1e-6f;\n"
    "    }\n"
    "    float4 o;\n"
    "    if ((off || drej) && (gFlags & 4u) != 0u) o = gCur.Load(int3(p, 0));\n"
    "    else o = histCR(clamp(up, 0.0f, 1.0f));\n"
    "    if ((gFlags & 8u) == 0u) o = saturate(o);\n"
    "    oOut[p] = o;\n"
    "    InterlockedAdd(gs[0], 1u);\n"
    "    if (off) InterlockedAdd(gs[1], 1u);\n"
    "    if (drej) InterlockedAdd(gs[2], 1u);\n"
    "  }\n"
    "  GroupMemoryBarrierWithGroupSync();\n"
    "  if (gi == 0u) { oStat.InterlockedAdd(0, gs[0]); oStat.InterlockedAdd(4, gs[1]); oStat.InterlockedAdd(8, gs[2]); }\n"
    "}\n";

void rel(IUnknown *p) { if (p != nullptr) p->Release(); }

void release_all()
{
    if (g_rb != nullptr && g_rb_map != nullptr) g_rb->Unmap(0, nullptr);
    g_rb_map = nullptr;
    rel(g_pso); g_pso = nullptr;
    rel(g_rs); g_rs = nullptr;
    rel(g_heap); g_heap = nullptr;
    rel(g_hist); g_hist = nullptr;
    rel(g_hdep); g_hdep = nullptr;
    rel(g_stat); g_stat = nullptr;
    rel(g_zero); g_zero = nullptr;
    rel(g_rb); g_rb = nullptr;
    rel(g_qh); g_qh = nullptr;
    for (ID3D12Resource *r : g_retired) rel(r);
    g_retired.clear();
    g_dev = nullptr;
    g_w = g_h = 0; g_fmt = DXGI_FORMAT_UNKNOWN;
    g_kept_frame = 0;
    g_hdep_ok = false; g_hd_w = g_hd_h = 0; g_hd_fmt = DXGI_FORMAT_UNKNOWN;
    for (auto &p : g_pend) p = pend{};
    g_set_fv[0] = g_set_fv[1] = 0;
    a_active.store(false, std::memory_order_relaxed);
}

bool ini_path(wchar_t *path, size_t n)
{
    static const int anchor = 0;
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor), &hm))
        return false;
    wchar_t mod[MAX_PATH];
    const DWORD len = GetModuleFileNameW(hm, mod, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    wchar_t *slash = wcsrchr(mod, L'\\');
    if (slash == nullptr) return false;
    slash[1] = L'\0';
    _snwprintf_s(path, n, _TRUNCATE, L"%lsmgpu.ini", mod);
    return true;
}

void read_keys()
{
    int n = 1, h = 1;   // LR109: NrPaceHold default ON
    wchar_t path[MAX_PATH];
    if (ini_path(path, MAX_PATH))
    {
        FILE *f = nullptr;
        if (_wfopen_s(&f, path, L"rb") == 0 && f != nullptr)
        {
            std::vector<char> buf(mgpu::config::MAX_BYTES + 2u, '\0');
            const size_t got = fread(buf.data(), 1, mgpu::config::MAX_BYTES + 1u, f);
            fclose(f);
            if (got <= mgpu::config::MAX_BYTES)
            {
                buf[got] = '\0';
                if (const char *v = mgpu::config::find(buf.data(), got, "NrInterval")) n = atoi(v);
                if (const char *v = mgpu::config::find(buf.data(), got, "NrPaceHold")) h = atoi(v) != 0 ? 1 : 0;
            }
        }
    }
    int expect = -1;
    g_n.compare_exchange_strong(expect, mgpu::nr_interval::clamp_n(n), std::memory_order_relaxed);
    expect = -1;
    g_hold.compare_exchange_strong(expect, h, std::memory_order_relaxed);
}

DXGI_FORMAT typed(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS:          return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:          return DXGI_FORMAT_R16_UNORM;
    default: return f;
    }
}
bool is_float(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R11G11B10_FLOAT ||
           f == DXGI_FORMAT_R32G32B32A32_FLOAT;
}

// A copy texture with `src`'s description, for CopyResource (no UAV needed).
HRESULT make_like(ID3D12Device *dev, const D3D12_RESOURCE_DESC &src, ID3D12Resource **out)
{
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d = src;
    d.MipLevels = 1; d.DepthOrArraySize = 1; d.SampleDesc.Count = 1; d.SampleDesc.Quality = 0;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN; d.Alignment = 0;
    d.Flags = D3D12_RESOURCE_FLAG_NONE;
    return dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                        nullptr, IID_PPV_ARGS(out));
}

HRESULT make_buf(ID3D12Device *dev, D3D12_HEAP_TYPE t, UINT64 n, bool uav, D3D12_RESOURCE_STATES st,
                 ID3D12Resource **out)
{
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = t;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = n; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = DXGI_FORMAT_UNKNOWN; d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    return dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(out));
}

bool fail(const char *what, HRESULT hr)
{
    char l[320];
    snprintf(l, sizeof l, "[MGPU][NE1] reuse is off for this run: %s (0x%08X). Every frame is neural-rendered.",
             what, (unsigned)hr);
    mgpu::diag::error(l);
    release_all();
    g_off_this_arm = true;
    a_failed.store(true, std::memory_order_relaxed);
    return false;
}

bool build(ID3D12Device *dev, ID3D12Resource *out)
{
    const D3D12_RESOURCE_DESC od = out->GetDesc();
    if (od.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || od.Width == 0 || od.Height == 0)
        return fail("the neural output is not a 2D texture", E_INVALIDARG);
    pfn_d3dcompile compile = (pfn_d3dcompile)mgpu::d3dcompile();
    if (compile == nullptr) return fail("D3DCompile is not available", E_NOINTERFACE);
    ID3DBlob *cs = nullptr, *err = nullptr;
    HRESULT hr = compile(kHLSL, strlen(kHLSL), "nrreuse", nullptr, nullptr, "main", "cs_5_1",
                         D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &err);
    if (FAILED(hr) || cs == nullptr)
    {
        char l[900];
        snprintf(l, sizeof l, "[MGPU][NE1] warp kernel failed to compile: 0x%08X %s", (unsigned)hr,
                 err != nullptr ? (const char *)err->GetBufferPointer() : "");
        mgpu::diag::error(l);
        if (err != nullptr) err->Release();
        return fail("kernel compile", hr);
    }
    if (err != nullptr) err->Release();

    D3D12_DESCRIPTOR_RANGE rng[2] = {};
    rng[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rng[0].NumDescriptors = 5;
    rng[0].BaseShaderRegister = 0; rng[0].OffsetInDescriptorsFromTableStart = 0;
    rng[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; rng[1].NumDescriptors = 2;
    rng[1].BaseShaderRegister = 0; rng[1].OffsetInDescriptorsFromTableStart = 5;
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].DescriptorTable.NumDescriptorRanges = 2; rp[0].DescriptorTable.pDescriptorRanges = rng;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[1].Constants.ShaderRegister = 0; rp[1].Constants.Num32BitValues = 12;
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_STATIC_SAMPLER_DESC ss{};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.MaxLOD = D3D12_FLOAT32_MAX; ss.ShaderRegister = 0;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 2; rsd.pParameters = rp; rsd.NumStaticSamplers = 1; rsd.pStaticSamplers = &ss;
    ID3DBlob *sig = nullptr;
    hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (err != nullptr) { err->Release(); err = nullptr; }
    if (SUCCEEDED(hr))
    {
        hr = dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_rs));
        sig->Release();
    }
    if (SUCCEEDED(hr))
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = g_rs;
        pd.CS.pShaderBytecode = cs->GetBufferPointer();
        pd.CS.BytecodeLength = cs->GetBufferSize();
        hr = dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_pso));
    }
    cs->Release();
    if (FAILED(hr)) return fail("root signature / pipeline", hr);

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 2u * kDescPerSet;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_heap));
    if (FAILED(hr)) return fail("descriptor heap", hr);
    g_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    g_w = (unsigned)od.Width; g_h = od.Height; g_fmt = od.Format;
    hr = make_like(dev, od, &g_hist);
    if (FAILED(hr)) return fail("the kept-frame texture", hr);
    hr = make_buf(dev, D3D12_HEAP_TYPE_DEFAULT, 16, true, D3D12_RESOURCE_STATE_COPY_DEST, &g_stat);
    if (SUCCEEDED(hr)) hr = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, 256, false, D3D12_RESOURCE_STATE_GENERIC_READ, &g_zero);
    if (SUCCEEDED(hr)) hr = make_buf(dev, D3D12_HEAP_TYPE_READBACK, kSlots * kStride, false,
                                     D3D12_RESOURCE_STATE_COPY_DEST, &g_rb);
    if (FAILED(hr)) return fail("statistics buffers", hr);
    {
        void *z = nullptr;
        D3D12_RANGE none{ 0, 0 };
        hr = g_zero->Map(0, &none, &z);
        if (FAILED(hr) || z == nullptr) return fail("statistics buffer map", hr);
        memset(z, 0, 256);
        g_zero->Unmap(0, nullptr);
        void *r = nullptr;
        D3D12_RANGE all{ 0, kSlots * kStride };
        hr = g_rb->Map(0, &all, &r);
        if (FAILED(hr) || r == nullptr) return fail("readback map", hr);
        g_rb_map = (const unsigned char *)r;
    }
    D3D12_QUERY_HEAP_DESC qd{};
    qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; qd.Count = kSlots * 2u;
    if (FAILED(dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&g_qh)))) g_qh = nullptr;   // timing is optional

    g_dev = dev;
    g_kept_frame = 0;
    a_failed.store(false, std::memory_order_relaxed);
    a_active.store(true, std::memory_order_relaxed);
    char l[300];
    snprintf(l, sizeof l, "[MGPU][NE1] reuse ready: %ux%u (format %d), one kept neural frame + its depth on the "
             "neural card (%.1f MB).", g_w, g_h, (int)g_fmt, (double)g_w * g_h * 8.0 / 1048576.0);
    mgpu::diag::info(l);
    return true;
}

void barrier(ID3D12GraphicsCommandList *cl, ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    if (r == nullptr || a == b) return;
    D3D12_RESOURCE_BARRIER rb{};
    rb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    rb.Transition.pResource = r;
    rb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    rb.Transition.StateBefore = a;
    rb.Transition.StateAfter = b;
    cl->ResourceBarrier(1, &rb);
}

void report(bool force)
{
    const ULONGLONG now = GetTickCount64();
    if (w_t0 == 0) w_t0 = now;
    const unsigned long long frames = w_neural + w_reused;
    if (!force && (now - w_t0 < 10000ull || frames == 0)) return;
    if (frames == 0) { w_t0 = now; return; }
    const double px = w_px ? (double)w_px : 1.0;
    const float off = (float)(100.0 * w_off / px), dep = (float)(100.0 * w_dep / px);
    const float gms = w_gpu_n ? (float)(w_gpu / w_gpu_n) : 0.0f;
    const float rp = (float)(100.0 * (double)w_reused / (double)frames);
    a_gpu_ms.store(gms); a_off.store(off); a_dep.store(dep); a_reused_pct.store(rp);
    using mgpu::nr_interval::why;
    char l[700];
    snprintf(l, sizeof l, "[MGPU][NE1] NrInterval %d: %llu neural, %llu reused (%.0f%%) | warp GPU %.3f ms, filled from "
             "the game frame: off-screen %.1f%% depth %.1f%% | not reused: no vectors %llu, no kept frame %llu, "
             "fresh %llu (cuts %u), too old %llu, other path %llu.",
             g_n.load(std::memory_order_relaxed), w_neural, w_reused, (double)rp, (double)gms, (double)off,
             (double)dep, w_why[(int)why::no_mv], w_why[(int)why::no_hist], w_why[(int)why::fresh], g_cuts,
             w_why[(int)why::stale], w_why[(int)why::path]);
    mgpu::diag::info(l);
    w_neural = w_reused = w_px = w_off = w_dep = 0;
    for (auto &x : w_why) x = 0;
    w_gpu = 0.0; w_gpu_n = 0; w_t0 = now;
}

// Readbacks whose list has finished.
void collect(ID3D12Fence *fence)
{
    if (fence == nullptr || g_rb_map == nullptr) return;
    const unsigned long long done = fence->GetCompletedValue();
    if (done == ~0ull) return;   // device removed
    for (unsigned i = 0; i < kSlots; ++i)
    {
        if (!g_pend[i].used || g_pend[i].fv > done) continue;
        g_pend[i].used = false;
        unsigned v[3];
        memcpy(v, g_rb_map + i * kStride, sizeof v);
        if (v[0] == 0) continue;
        w_px += v[0]; w_off += v[1]; w_dep += v[2];
        // Most of the picture had to come from the game frame: the next frame
        // is neural-rendered whatever the count says (nr_interval::cut).
        if (mgpu::nr_interval::cut(v[0], (unsigned long long)v[1] + v[2]))
        { g_fresh.store(true, std::memory_order_relaxed); ++g_cuts; a_cuts.store(g_cuts, std::memory_order_relaxed); }
        if (g_qh != nullptr && g_ts_freq > 0.0)
        {
            unsigned long long t[2];
            memcpy(t, g_rb_map + i * kStride + 32, sizeof t);
            if (t[1] > t[0]) { w_gpu += (double)(t[1] - t[0]) * 1000.0 / g_ts_freq; ++w_gpu_n; }
        }
    }
}

// The kept depth texture: same description as the stream's depth. When that
// changes (LR1 follows a DLSS quality change), the old copy may still be read
// by a list in flight - it is retired, not freed.
bool depth_like(ID3D12Device *dev, ID3D12Resource *depth)
{
    const D3D12_RESOURCE_DESC dd = depth->GetDesc();
    if (g_hdep != nullptr && (unsigned)dd.Width == g_hd_w && dd.Height == g_hd_h && dd.Format == g_hd_fmt) return true;
    if (g_hdep != nullptr) { g_retired.push_back(g_hdep); g_hdep = nullptr; }
    if (FAILED(make_like(dev, dd, &g_hdep))) { g_hdep = nullptr; return false; }
    g_hd_w = (unsigned)dd.Width; g_hd_h = dd.Height; g_hd_fmt = dd.Format;
    return true;
}
} // namespace

int interval()
{
    int n = g_n.load(std::memory_order_relaxed);
    if (n < 0) { read_keys(); n = g_n.load(std::memory_order_relaxed); }
    return n;
}
void set_interval(int n)
{
    n = mgpu::nr_interval::clamp_n(n);
    if (g_n.exchange(n, std::memory_order_relaxed) != n) g_fresh.store(true, std::memory_order_relaxed);
}
bool hold()
{
    int h = g_hold.load(std::memory_order_relaxed);
    if (h < 0) { read_keys(); h = g_hold.load(std::memory_order_relaxed); }
    return h != 0;
}
void set_hold(bool on) { g_hold.store(on ? 1 : 0, std::memory_order_relaxed); }
bool take_fresh() { return g_fresh.exchange(false, std::memory_order_relaxed); }
void ask_fresh()  { g_fresh.store(true, std::memory_order_relaxed); }
unsigned long long kept_frame() { return g_kept_frame; }

bool ready(ID3D12Resource *out)
{
    if (g_off_this_arm || g_dev == nullptr || g_kept_frame == 0 || out == nullptr) return false;
    const D3D12_RESOURCE_DESC od = out->GetDesc();
    return (unsigned)od.Width == g_w && od.Height == g_h && od.Format == g_fmt;
}

void drop() { g_kept_frame = 0; }

bool keep(const keep_in &in)
{
    if (interval() <= 1 || g_off_this_arm) return false;
    if (in.dev == nullptr || in.cl == nullptr || in.out == nullptr) { g_kept_frame = 0; return false; }
    if (g_dev == nullptr)
    {
        if (!build(in.dev, in.out)) return false;
    }
    else if (g_dev != in.dev)
    {
        mgpu::diag::error("[MGPU][NE1] the neural device changed without a release - reuse is off until the "
                          "stream restarts.");
        g_off_this_arm = true;
        a_failed.store(true, std::memory_order_relaxed);
        g_kept_frame = 0;
        return false;
    }
    {
        const D3D12_RESOURCE_DESC od = in.out->GetDesc();
        if ((unsigned)od.Width != g_w || od.Height != g_h || od.Format != g_fmt)
        {
            // The old copy may still be in flight: retire it and keep at the new size.
            g_retired.push_back(g_hist); g_hist = nullptr;
            if (FAILED(make_like(in.dev, od, &g_hist))) { g_hist = nullptr; fail("the kept-frame texture (resize)", E_FAIL); return false; }
            g_w = (unsigned)od.Width; g_h = od.Height; g_fmt = od.Format;
        }
    }
    ID3D12GraphicsCommandList *cl = in.cl;
    barrier(cl, in.out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(cl, g_hist, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyResource(g_hist, in.out);
    barrier(cl, g_hist, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(cl, in.out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g_hdep_ok = false;
    if (in.depth != nullptr && depth_like(in.dev, in.depth))
    {
        barrier(cl, in.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        barrier(cl, g_hdep, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyResource(g_hdep, in.depth);
        barrier(cl, g_hdep, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        barrier(cl, in.depth, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        g_hdep_ok = true;
    }
    g_kept_frame = in.game_frame != 0 ? in.game_frame : 1ull;
    return true;
}

bool warp(const warp_in &in)
{
    if (g_off_this_arm || g_dev == nullptr || g_hist == nullptr || g_kept_frame == 0) return false;
    if (in.dev != g_dev || in.cl == nullptr || in.out == nullptr || in.mv == nullptr || in.mv_w == 0 || in.mv_h == 0)
        return false;
    if (!ready(in.out)) return false;
    // LR108: never rewrite a descriptor set an earlier list may still read.
    const unsigned par = in.parity & 1u;
    if (in.fence != nullptr && !mgpu::nr_interval::set_free(in.fence->GetCompletedValue(), g_set_fv[par]))
    {
        if (g_set_busy++ == 0ull)
            mgpu::diag::warn("[MGPU][NE1] a reuse warp was skipped: its descriptor set was still in use by an earlier "
                             "neural list. That frame is shown without NR and the next is neural (said once).");
        return false;
    }
    collect(in.fence);
    if (g_ts_freq == 0.0 && in.q != nullptr)
    {
        UINT64 fq = 0;
        if (SUCCEEDED(in.q->GetTimestampFrequency(&fq)) && fq != 0) g_ts_freq = (double)fq;
    }
    if (!g_said_on)
    {
        g_said_on = true;
        char l[300];
        snprintf(l, sizeof l, "[MGPU][NE1] neural rendering on 1 of every %d frames: the frames between show the last "
                 "neural frame moved with the motion vectors. NrInterval=1 turns this off.", interval());
        mgpu::diag::info(l);
    }

    // What the warp may use this frame.
    D3D12_RESOURCE_DESC dd{};
    if (in.depth != nullptr) dd = in.depth->GetDesc();
    const bool has_d = in.depth != nullptr && g_hdep_ok && g_hdep != nullptr;
    const D3D12_RESOURCE_DESC od = in.out->GetDesc();
    const DXGI_FORMAT vf = typed(g_fmt);
    bool fill = false;
    DXGI_FORMAT cf = DXGI_FORMAT_UNKNOWN;
    if (in.cur != nullptr)
    {
        const D3D12_RESOURCE_DESC cd = in.cur->GetDesc();
        cf = typed(cd.Format);
        // Only a picture of the same size and the same kind of values (float vs
        // 0..1) fills the gaps; otherwise the warped frame is used everywhere.
        fill = cd.Width == od.Width && cd.Height == od.Height && is_float(cf) == is_float(vf);
    }

    ID3D12GraphicsCommandList *cl = in.cl;
    const unsigned slot = g_slot;
    g_slot = (g_slot + 1u) % kSlots;
    const bool slot_free = !g_pend[slot].used;
    if (g_qh != nullptr && slot_free) cl->EndQuery(g_qh, D3D12_QUERY_TYPE_TIMESTAMP, slot * 2u);

    cl->CopyBufferRegion(g_stat, 0, g_zero, 0, 16);
    barrier(cl, g_stat, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    ID3D12Device *dev = in.dev;
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += (SIZE_T)(in.parity & 1u) * kDescPerSet * g_inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    sv.Format = vf;                    dev->CreateShaderResourceView(g_hist, &sv, h); h.ptr += g_inc;
    sv.Format = fill ? cf : vf;        dev->CreateShaderResourceView(fill ? in.cur : nullptr, &sv, h); h.ptr += g_inc;
    sv.Format = in.mv_fmt;             dev->CreateShaderResourceView(in.mv, &sv, h); h.ptr += g_inc;
    sv.Format = has_d ? typed(dd.Format) : DXGI_FORMAT_R32_FLOAT;
    dev->CreateShaderResourceView(has_d ? in.depth : nullptr, &sv, h); h.ptr += g_inc;
    sv.Format = has_d ? typed(g_hd_fmt) : DXGI_FORMAT_R32_FLOAT;
    dev->CreateShaderResourceView(has_d ? g_hdep : nullptr, &sv, h); h.ptr += g_inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uv.Format = vf;                    dev->CreateUnorderedAccessView(in.out, nullptr, &uv, h); h.ptr += g_inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC bv{};
    bv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    bv.Format = DXGI_FORMAT_R32_TYPELESS;
    bv.Buffer.NumElements = 4;
    bv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    dev->CreateUnorderedAccessView(g_stat, nullptr, &bv, h);

    ID3D12DescriptorHeap *hs[1] = { g_heap };
    cl->SetDescriptorHeaps(1, hs);
    cl->SetComputeRootSignature(g_rs);
    cl->SetPipelineState(g_pso);
    D3D12_GPU_DESCRIPTOR_HANDLE gh = g_heap->GetGPUDescriptorHandleForHeapStart();
    gh.ptr += (UINT64)(in.parity & 1u) * kDescPerSet * g_inc;
    cl->SetComputeRootDescriptorTable(0, gh);
    unsigned flags = 0;
    if (has_d) flags |= F_DEPTH;
    if (has_d && in.d_inverted) flags |= F_DINV;
    if (fill) flags |= F_FILL;
    if (is_float(vf)) flags |= F_FLOAT;
    const float dtol = 0.10f;
    UINT c[12];
    c[0] = g_w; c[1] = g_h;
    c[2] = in.mv_w; c[3] = in.mv_h;
    c[4] = has_d ? (unsigned)dd.Width : 1u; c[5] = has_d ? dd.Height : 1u;
    c[6] = has_d ? g_hd_w : 1u; c[7] = has_d ? g_hd_h : 1u;
    memcpy(&c[8], &in.mv_sx, 4); memcpy(&c[9], &in.mv_sy, 4);
    c[10] = flags;
    memcpy(&c[11], &dtol, 4);
    cl->SetComputeRoot32BitConstants(1, 12, c, 0);
    cl->Dispatch((g_w + 7u) / 8u, (g_h + 7u) / 8u, 1);

    D3D12_RESOURCE_BARRIER ub{};
    ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    ub.UAV.pResource = in.out;
    cl->ResourceBarrier(1, &ub);
    barrier(cl, g_stat, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (slot_free)
    {
        cl->CopyBufferRegion(g_rb, (UINT64)slot * kStride, g_stat, 0, 16);
        if (g_qh != nullptr)
        {
            cl->EndQuery(g_qh, D3D12_QUERY_TYPE_TIMESTAMP, slot * 2u + 1u);
            cl->ResolveQueryData(g_qh, D3D12_QUERY_TYPE_TIMESTAMP, slot * 2u, 2, g_rb, (UINT64)slot * kStride + 32u);
        }
        if (in.fence != nullptr) { g_pend[slot].used = true; g_pend[slot].fv = in.fence_value; }
    }
    barrier(cl, g_stat, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    if (in.fence != nullptr) g_set_fv[par] = in.fence_value;   // LR108: this set is read until that value
    return true;
}

void note(mgpu::nr_interval::why w)
{
    using mgpu::nr_interval::why;
    if (w == why::every || w == why::nr_off) { if (w_neural + w_reused != 0) report(true); return; }
    if (w == why::reuse) { ++w_reused; ++g_reused; a_reused.store(g_reused, std::memory_order_relaxed); }
    else
    {
        ++w_neural; ++g_neural; a_neural.store(g_neural, std::memory_order_relaxed);
        const int i = (int)w;
        if (i >= 0 && i < 9) ++w_why[i];
    }
    report(false);
}

stats snapshot()
{
    stats s;
    s.active = a_active.load(); s.failed = a_failed.load();
    s.interval = g_n.load() < 0 ? 1 : g_n.load();
    s.gpu_ms = a_gpu_ms.load(); s.rej_off = a_off.load(); s.rej_depth = a_dep.load();
    s.reused_pct = a_reused_pct.load();
    s.neural = a_neural.load(); s.reused = a_reused.load(); s.cuts = a_cuts.load();
    return s;
}

void release()
{
    if (w_neural + w_reused != 0) report(true);
    release_all();
    g_off_this_arm = false;
    g_said_on = false;
    g_fresh.store(false, std::memory_order_relaxed);
    a_failed.store(false, std::memory_order_relaxed);
}
}
