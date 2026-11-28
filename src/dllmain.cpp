// MGPU Bridge - Cross-Adapter Bridge, Milestone 0 (Gate P0)
//
// T1: register the add-on with stock ReShade, write one init log line.
// T2: per device event, a provisional game-LUID capture (first d3d12
//     device) and a one-time adapter-table enumeration; the selection
//     itself is deferred to the swapchain-derived game LUID (init_swapchain)
//     - the four rules of brief section 06 live in adapter.hpp/adapter.cpp.
// T3: the bridge thread (spawned on the game thread from
//     on_init_swapchain only, never from on_init_device and never from
//     DllMain) creates the private device on the selected adapter;
//     destroy_device events are logged, and the game's own device
//     release triggers the bridge thread's orderly teardown.
// T4: captures this module's own HMODULE at DLL_PROCESS_ATTACH and exposes
//     it via mgpu::module_handle() - the window class's hInstance must be
//     the add-on's handle, and GetModuleHandle(nullptr) returns the game's
//     module, not ours (brief section 00, exception 1).
//
// Convention verified against crosire/reshade v6.8.0
// (18deaa52de0c425a78b329e9cb3c497281cd00ec), include/reshade.hpp,
// include/reshade_events.hpp and examples/01-fps_limit: add-ons export
// NAME and DESCRIPTION, and DllMain calls reshade::register_addon(hModule),
// which fails cleanly if ReShade is absent or its add-on API is older
// than RESHADE_API_VERSION.
//
// API 20 note (verified in reshade_events.hpp at the pinned SHA): there
// is no reshade_init / reshade_unload addon event, and no
// device_removed / device_restored. The device lifecycle event is
// destroy_device - void (api::device *) - fired before
// ID3D12Device::Release. Teardown is therefore driven from
// destroy_device on the game's device.
//
// get_native() returns uint64_t: unwrapping it to ID3D12Device * needs
// reinterpret_cast, not static_cast (integer to pointer is only
// reinterpret_cast). GetAdapterLuid() takes no parameters and returns
// the LUID by value - there is no SUCCEEDED to check.

#include <windows.h>
#include <d3d12.h>
#include <dxgi.h>   // R241d: IDXGISwapChain::GetFullscreenState
#include <cstdio>     // P1.6: snprintf. This file had no formatted logging before.
#include <cstring>    // R137: strstr, to spot the depth tap by its effect name.
#include <cwchar>     // R142: wcsrchr, to split our own module path for [R142].
#include <cwctype>    // RS2: towlower
#include <atomic>     // R138: the present counter and the said-once flags.

// ---- R141: BUILD IDENTITY, SAID ONCE, FIRST ----
//
// The add-on has never logged what it is. ReShade prints
// 'Registered add-on "MGPU Bridge" v0.0.0.0' - the version field was never
// filled in - so every report has had to identify the build by the FILE SIZE
// IN BYTES. Two days of issue 15 triage were spent that way, and one run was
// nearly taken against a stale binary because 382,464 and 416,768 look alike
// in a folder listing.
//
// __DATE__ and __TIME__ are deliberate: they need no CI change and no build
// system co-operation, and a timestamp cannot be stale in the way a version
// constant that somebody forgot to bump can be. The version string beside it
// is bumped by hand at release and the two disagreeing is itself information.
// R173. BUMPED 2026-09-19, and the comment above had already named this exact
// hazard: "the version string beside it is bumped by hand at release and the
// two disagreeing is itself information". It was not bumped when this tree
// became 0.2.4, so the first Cyberpunk run of the R167 build reported
// "MGPU Bridge 0.2.3 | built Sep 19 2026 14:44:47" - a correct timestamp under
// a wrong name, on the one line whose entire job is to stop a report
// misidentifying a build. Caught by a control run rather than by a reader,
// which is the only reason it is not in somebody's issue thread.
#include "version.h"   // LR117: MGPU_VERSION_STR, MGPU_SOURCE_TAG - shared with the file's version info
// VR2: the fork's build tag, shared by the R141 log line and the panel footer
// so the two can never disagree. Bump it with every shipped change.
// BV1: which of the two builds this is, in the R141 line and the panel footer.
#ifdef MGPU_PRODUCTION
#define MGPU_FLAVOUR "release"
#else
#define MGPU_FLAVOUR "diagnostic"
#endif

// TR3: the same identity for the tray icon's About box (tray.cpp).
namespace mgpu
{
const char *about_version() { return MGPU_VERSION_STR; }
const char *about_build()   { return MGPU_SOURCE_TAG ", built " __DATE__; }
}


// ---- P6.4: the overlay panel ----
//
// reshade.hpp wires up the ImGui function table ONLY when IMGUI_VERSION_NUM is
// already defined when it is included - the block is #if'd on that - and the
// table is bound inside register_addon. So imgui.h has to come first, in THIS
// translation unit, because this is where register_addon is called.
//
// GUARDED, because the ImGui headers are a dependency this repo may not carry
// and a build that fails on the rig at 3am is worse than a build with no panel.
// Without them the add-on compiles exactly as before and the P6.3 hotkeys are
// the control; the startup log says which of the two you got, so a missing
// panel is never a mystery.
//
// P7.1: TWO THINGS THE HEADER DEMANDS AND WILL NOT INFER.
//   1. ImTextureID must be 8 bytes. reshade_overlay.hpp has a static_assert on
//      exactly that, because ReShade passes a resource_view through it. ImGui's
//      default is a void*, which IS 8 bytes on x64 - the assert would pass - but
//      ReShade itself is compiled with ImTextureID=ImU64 and a type that merely
//      happens to be the same width is not the same type in the structs either
//      side of the table. Define it, the way ReShade's own build does.
//   2. The version must be EXACTLY 19250 (ImGui 1.92.5). reshade_overlay.hpp
//      #errors on anything else - the function table is a version-numbered
//      struct of raw pointers, so a near-miss is a silent ABI mismatch and the
//      header refuses rather than letting it happen. Vendor that exact tag.
#if defined(__has_include)
#  if __has_include(<imgui.h>)
#    define MGPU_HAVE_IMGUI 1
#    define ImTextureID ImU64
#    include <imgui.h>
#  endif
#endif

#include <reshade.hpp>
#include "panel_theme.hpp"   // TH1
#include "tstab.hpp"         // TC1
#include "nrreuse.hpp"       // NE1
#include "cpuprof.hpp"       // CP1
#include "panel_anim.hpp"    // PA1

#include "adapter.hpp"
#include "diag.hpp"
#include "gpu1_context.hpp"
#include "calibrator.hpp"
#include "probe.hpp"
#include "hud_probe.hpp"   // HUD1
#include "sl_tags.hpp"   // SLT3 early_install
#include "dx11_probe.hpp"     // R227: DX11 transport-hop probe, off unless Dx11Probe=1
#include "dx11_producer.hpp"  // R227: the DX11 producer, off unless DX11=1
#include "mvec_census.hpp"    // R253: D3D11 vector census, off unless MVecCensus=1
#include "mvec_extract.hpp"   // R280: the virtual velocity target (D3D12, no NGX contract)
#include "tex_census.hpp"     // R279: TexCensus=1 instrument, off by default
#include "sl_probe.hpp"   // SL1
#include "worker.hpp"
#include "hotkeys.hpp"   // HK1
#include <cstdarg>        // HK15: tipf
#include "capture.hpp"   // SS1 / VR1 / BM1
#include "framewarp.hpp" // FW1
#include "hdr.hpp"       // HD1
#include "crashlog.hpp"  // CR1
#include "steam_hooks.hpp"      // SH1
#include "replay.hpp"    // BM2
#include "cursormap.hpp" // MC2
#include "live_panel.hpp" // PP1: PanelOverPicture (upstream 0.4.0, NO1950)
#include "gamepresent.hpp" // GP1 (experiment)
#include <shellapi.h>     // SS1: open the captures folder

extern "C" __declspec(dllexport) const char *NAME = "Atomic MGPU Bridge";
extern "C" __declspec(dllexport) const char *DESCRIPTION =
    "Renders the game on one GPU and runs neural rendering, frame generation and the display on a second GPU";

#define MGPU_STR2(s) #s
#define MGPU_STR(s) MGPU_STR2(s)

// T4 (brief section 00, exception 1): the add-on's own module handle,
// captured at DLL_PROCESS_ATTACH. GetModuleHandle(nullptr) returns the
// *game's* module, not ours, so the T4 window class's hInstance must be
// this handle. The accessor is declared in worker.cpp (the file manifest
// is closed, so no new header is added); it is ordinary C++ linkage,
// resolved within this DLL at link time.
static HMODULE g_module = nullptr;

namespace mgpu
{
    HMODULE module_handle()
    {
        return g_module;
    }
}

// T2: both init_device and init_swapchain are the game's own separate API
// calls - ReShade's CreateDXGIFactory1 hook is fully unwound when they
// fire, so the enumeration's factory creation does not recurse into
// add-on init. (Swapchain CREATION stays off the game thread entirely -
// that is the re-entrancy hazard, handled in T4+.)
// The bridge thread is deliberately NOT started here. UE5 probes every
// adapter before settling, and ReShade loads and unloads this add-on once
// per probe - five cycles per launch on this rig. A thread started here
// would wait on a ready event that cannot be set (rule 2: no selection is
// possible before a swapchain exists), and would then be torn down inside
// ReShade's unload window. That killed the game process on the rig: the
// module unmaps while the thread is still executing inside it and the
// thread faults on unmapped code, with no log line possible because the
// code that would write it is gone. It is a race - the same binary
// launched cleanly minutes earlier - so the fix is to have no thread
// during a probe cycle at all, not to make the teardown faster.
// ensure_started() therefore lives only in on_init_swapchain, which fires
// once, on the real render device.
// SA1: steam_appid.txt next to the game's exe. Without it, a Steam game started
// from its exe hands itself back to Steam, and Steam relaunches it with its
// overlay DLL injected - the overlay that crashed in DXGI present (Oct-Nov
// 2026 logs, gameoverlayrenderer64.dll+0x9b700). When the game is running under
// Steam (Steam sets SteamAppId for what it launches) and the file is missing,
// it is written once, so the NEXT launch from the exe stays out of Steam's
// relaunch. A game update that deletes it gets it back the same way.
// SA4: OFF BY DEFAULT, AND NOT IN THE PANEL. It never helped a game started
// from Steam: Steam injects the overlay before the game looks for the file
// (2026-11-07 log: started by Steam, file present, overlay loaded). The
// overlay guard (SO1, crashlog.cpp) is what keeps such a crash from ending
// the game. SteamAppIdFile=1 still writes it, for starting from the exe.
// Runs on the first device event, not in DllMain.
// SA2: state for the log line. 0 = not checked yet, 1 = game not started by
// Steam (nothing to do), 2 = file present, 3 = written this run, 4 = missing
// (option off), 5 = could not be written.
static int g_sa_state = 0;
static char g_sa_id[32] = {};
static void steam_appid_check(bool allow_write)
{
    char id[32] = {};
    DWORD n = GetEnvironmentVariableA("SteamAppId", id, sizeof id);
    if (n == 0 || n >= sizeof id) n = GetEnvironmentVariableA("SteamGameId", id, sizeof id);
    bool digits = (n > 0 && n < sizeof id);
    for (DWORD i = 0; digits && i < n; ++i) if (id[i] < '0' || id[i] > '9') digits = false;
    wchar_t path[MAX_PATH * 2] = {};
    const DWORD pl = GetModuleFileNameW(nullptr, path, MAX_PATH * 2);
    wchar_t *slash = (pl != 0 && pl < MAX_PATH * 2) ? wcsrchr(path, L'\\') : nullptr;
    if (slash == nullptr) { g_sa_state = 1; return; }
    wcscpy_s(slash + 1, (MAX_PATH * 2) - (size_t)(slash + 1 - path), L"steam_appid.txt");
    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) { g_sa_state = 2; return; }
    if (!digits) { g_sa_state = 1; return; }   // not launched by Steam
    memcpy(g_sa_id, id, n); g_sa_id[n] = 0;
    if (!allow_write) { g_sa_state = 4; return; }
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    char l[300];
    if (h == INVALID_HANDLE_VALUE)
    {
        g_sa_state = 5;
        snprintf(l, sizeof l, "[MGPU][SA1] steam_appid.txt could not be written next to the game's exe (error %lu). "
                 "Create it by hand with %s in it to keep Steam's overlay out when starting from the exe.",
                 GetLastError(), id);
        mgpu::diag::warn(l);
        return;
    }
    DWORD w = 0;
    const BOOL ok = WriteFile(h, id, n, &w, nullptr);
    CloseHandle(h);
    g_sa_state = (ok && w == n) ? 3 : 5;
    snprintf(l, sizeof l, "[MGPU][SA1] %s steam_appid.txt (%s) next to the game's exe: from the next launch, starting the "
             "exe directly stays out of Steam's relaunch and its overlay.",
             (ok && w == n) ? "wrote" : "FAILED to write", id);
    mgpu::diag::info(l);
}
static void steam_appid_file_once()
{
    static bool done = false;
    if (done) return;
    done = true;
    steam_appid_check(mgpu::gpu1::ui_ini_read("SteamAppIdFile", 0) != 0);   // SA4: off by default
    // SA3: say plainly, every run, what decides whether Steam's overlay is in
    // the process - the crash in gameoverlayrenderer64.dll+0x9b700 has come
    // back (2026-11-07) and the log could not tell which case it was.
    char id[32] = {};
    const DWORD n = GetEnvironmentVariableA("SteamAppId", id, sizeof id);
    const bool overlay = GetModuleHandleW(L"gameoverlayrenderer64.dll") != nullptr;
    static const char *const st[] = { "not checked", "absent (game not started by Steam)", "present",
                                      "written this run", "absent (not written; SteamAppIdFile=1 writes it)", "absent (could not be written)" };
    char l[400];
    snprintf(l, sizeof l, "[MGPU][SA3] Steam: started by Steam %s | steam_appid.txt next to the exe: %s | "
             "Steam overlay (gameoverlayrenderer64.dll) %s.%s",
             (n > 0 && n < sizeof id) ? "yes" : "no", st[(g_sa_state >= 0 && g_sa_state <= 5) ? g_sa_state : 0],
             overlay ? "LOADED" : "not loaded",
             overlay ? " A crash inside it is stepped over by the overlay guard (SteamOverlayGuard, [MGPU][SO1])." : "");
    mgpu::diag::info(l);
}

// SW2. How much stack a game thread gives us. REPORTED 2026-11-18 (Rise of
// the Tomb Raider): a stack overflow on the game's thread on the first frame
// through ReShade, with nothing in the log. Some engines run rendering on
// threads with small stacks; this writes, once per thread and event, the
// thread's stack size and how much is left when our callback starts, and
// warns again whenever less than 64 KB is left.
static void sw2_stack(const char *where)
{
    thread_local unsigned t_said = 0;   // bit per call site
    ULONG_PTR lo = 0, hi = 0;
    GetCurrentThreadStackLimits(&lo, &hi);
    const ULONG_PTR here = (ULONG_PTR)&lo;
    const unsigned long long total = (unsigned long long)(hi - lo);
    const unsigned long long left  = (unsigned long long)(here - lo);
    unsigned bit = 1u;
    for (const char *c = where; *c; ++c) bit = (bit * 31u) + (unsigned char)*c;
    bit = 1u << (bit % 31u);
    const bool first = (t_said & bit) == 0;
    static std::atomic<unsigned> low_said{0};
    const bool low = left < 64ull * 1024ull;
    if (!first && !(low && low_said.fetch_add(1) < 5)) return;
    t_said |= bit;
    char l[300];
    snprintf(l, sizeof l, "[MGPU][SW2] %s on thread %lu: stack %llu KB, %llu KB left%s", where,
             GetCurrentThreadId(), total / 1024ull, left / 1024ull,
             low ? " - LOW: a game thread this tight can overflow inside the mod or ReShade" : "");
    if (low) mgpu::diag::warn(l); else mgpu::diag::info(l);
}

// RS3. ReShade's built-in "Effect Runtime Sync" add-on (source read:
// crosire/reshade examples/15-effect_runtime_sync, BSD-3) is loaded in every
// game but does NOTHING unless ReShade.ini says [ADDON] SyncEffectRuntimes=1
// (ticked once in its settings, or default-on when a VR runtime DLL is
// present). When on, every technique/uniform/effects-state change on one
// runtime is repeated on all others - and the repeat fires the same event on
// the other runtime, which repeats it back: game runtime -> bridge picture
// runtime -> game runtime ... until the stack runs out (Rise of the Tomb
// Raider, 2026-11-18). The add-on re-reads that key every time a runtime is
// created, and ours registers before the game's swap chain exists, so writing
// SyncEffectRuntimes=0 here switches it off for this very session - no
// restart, and the add-on itself stays installed.
static void rs3_stop_runtime_sync()
{
    bool sync = false;
    const bool set = reshade::get_config_value(nullptr, "ADDON", "SyncEffectRuntimes", sync);
    const bool vr = GetModuleHandleW(L"openvr_api.dll") != nullptr || GetModuleHandleW(L"openxr_loader.dll") != nullptr;
    if ((set && !sync) || (!set && !vr))
    {
        mgpu::diag::info("[MGPU][RS2] ReShade's runtime sync is off (correct for the bridge).");
        return;
    }
    reshade::set_config_value(nullptr, "ADDON", "SyncEffectRuntimes", false);
    mgpu::diag::warn("[MGPU][RS2] ReShade's \"Effect Runtime Sync\" was set to synchronize runtimes "
                     "(SyncEffectRuntimes=1 in ReShade.ini). With the bridge's picture window that loops "
                     "forever and crashes the game, so it has been switched off (SyncEffectRuntimes=0) - "
                     "this takes effect now, no restart needed.");
}

static void on_init_device(reshade::api::device *device)
{
    steam_appid_file_once();   // SA1
    if (device != nullptr && device->get_api() == reshade::api::device_api::d3d12)   // XT2 (IN88): diagnostic only
        mgpu::calibrator::xt2_note_device(reinterpret_cast<void *>(static_cast<uintptr_t>(device->get_native())), device);
    // Every device event is logged; the first d3d12 one also captures the
    // provisional game LUID and builds the adapter table. No selection
    // here - brief rule 2 defers it to the swapchain-derived game LUID
    // (on_init_swapchain).
    mgpu::adapter::on_device(device);

    // ---- R101b RETRACTED. init_device was the wrong place. ----
    //
    // MEASURED: Dragon Sword and Dawnwalker stopped LAUNCHING - "Failed to
    // load add-on" on a SECOND D3D12CreateDevice, after the first instance
    // had unregistered. Plague Tale survived because its init order creates
    // the device once.
    //
    // The install site was not the real defect; it EXPOSED one. We patch
    // GetProcAddress slots in ~150 modules and nothing ever put them back, so
    // an add-on unload left every one of those slots pointing into a DLL that
    // is no longer there. install() at init_device made that unload/reload
    // cycle happen with the patches live. uninstall() is now called at
    // detach - see DllMain - and the install goes back to the swapchain
    // one-shot, which launched on every title.
    //
    // The early-install idea is NOT dead, but it needs a module walk that
    // does not depend on ToolHelp and an unload path that is proven first.
}

// ---- R78: THE MOTION VECTOR TRANSPORT'S ONE LINE OF GLUE ----
//
// The probe calls this from the render-target bind event, mid-frame, with the
// game's command list already open and the source already transitioned to
// copy_source - the probe issues that barrier and puts it back, because the
// barrier is a ReShade type and gpu1_context holds none.
//
// A FUNCTION POINTER RATHER THAN A CALL. probe.cpp does not include
// gpu1_context.hpp and must not start: the probe is a diagnostic that has to
// keep working in a build where the stream is inert, and a direct call would
// make the acquisition layer depend on the transport layer. So the transport
// hands the probe a pointer at startup and the probe knows nothing about what
// is on the other end of it.
//
// Inert unless MVec=3 and the stream is armed - the check is inside
// stream_mvec_copy, under the mutex that owns the answer.
static void mgpu_mvec_transport_hook(void *cmd_list_native, unsigned long long resource)
{
    mgpu::gpu1::stream_mvec_copy(cmd_list_native, resource);
}
// R232: the D3D11 twin - the game's context and its DLSS MotionVectors go to
// the DX11 producer, which hops them. Inert unless DX11=1 (one load).
static void mgpu_mvec_transport_hook_d3d11(void *context, unsigned long long resource)
{
    mgpu::dx11producer::on_mvec(context, reinterpret_cast<void *>(static_cast<uintptr_t>(resource)));
}

// R241d. DirectComposition composes through DWM, and DWM does not compose
// over an exclusive-fullscreen surface: a ROOTED visual shows nothing (Skyrim
// SK-3: Windowed=FALSE, DISCARD, ALLOW_MODE_SWITCH; NR on screen per the log,
// nothing visible). Our own IDXGISwapChain query on the game chain, one line.
static void note_game_fullscreen(reshade::api::swapchain *swapchain, const char *when)
{
    if (swapchain == nullptr || !mgpu::gpu1::dcomp_overlay_mode()) return;
    IDXGISwapChain *sc = reinterpret_cast<IDXGISwapChain *>(static_cast<uintptr_t>(swapchain->get_native()));
    if (sc == nullptr) return;
    BOOL fs = FALSE;
    if (FAILED(sc->GetFullscreenState(&fs, nullptr))) return;
    char l[640];
    if (fs)
    {
        snprintf(l, sizeof l,
                 "[MGPU][R241] the game's swap chain is EXCLUSIVE FULLSCREEN (%s). With DcompOverlay=1 the neural "
                 "output is a GPU 1 surface that reaches the display only through DWM composition; while the game "
                 "holds the display's direct flip (fullscreen, with or without optimizations) it is NOT shown - it "
                 "appears only on alt-tab. Set the game to windowed or borderless (Skyrim launcher: Windowed Mode + "
                 "Borderless), or leave DcompForceWindowed on so the add-on does it (R242).", when);
        mgpu::diag::error(l);
    }
    else
    {
        snprintf(l, sizeof l, "[MGPU][R241] the game's swap chain is windowed/borderless (%s): DirectComposition can show over it.", when);
        mgpu::diag::info(l);
    }
}
// R242. With DcompOverlay=1 on a D3D11 title, the composed output is not
// shown while the game holds the display's direct flip (fullscreen with
// optimizations: visible only on alt-tab, SK-3). Our output is a GPU 1
// surface and reaches a GPU 0 display only through DWM composition, so the
// game's chain must be windowed: created windowed here, and a later request
// for fullscreen refused. The game's fullscreen window is already a popup
// covering the monitor, so windowed in it is borderless - ReShade's own
// ForceWindowed does the same. D3D12 titles and DcompOverlay=0 are untouched.
// DcompForceWindowed=0 turns it off. Our own composition chain is D3D12 and
// never reaches the condition.
static std::atomic<unsigned> g_force_windowed_n{0};
static int g_mvec_tap12 = 0;   // R277: MVecTap on a D3D12 game chain, read once at init
static bool g_r280o_eval_yield = false;   // R280o: the evaluate route has delivered - the tap yields for the session (game render thread only)
// R273c. The R242 rule under the R273 detection: on a rig with more than one
// display the composition decision can still be PENDING when the game creates
// its first D3D11 chain (create_swapchain fires before the chain exists, so
// before the window and the game's card are known). A chain created exclusive
// fullscreen there would hold the display's direct flip, and a composition
// accepted a moment later would show nothing - SK-3's symptom, with no error
// anywhere. So while the decision is pending the chain is kept windowed as if
// composition were on; if the decision then refuses, the game simply runs
// windowed under the own-window mode, which works. Single display: the mode
// is never pending, so this is R242 exactly as it was.
static bool force_windowed_active(reshade::api::device_api api)
{
    // R277: D3D12 too. RE4 (2026-10-07) asked for exclusive fullscreen every
    // frame for two minutes; a D3D12 title that KEEPS it hides the composed
    // output exactly as SK-3 did on D3D11 (the chain holds the direct flip).
    // Same ReShade events, same mechanism; DcompForceWindowed=0 opts out.
    // R277c: back to D3D11 only. RE4-4 (mv52): refusing a D3D12 title's
    // exclusive request left it in a BORDERED window; on its own the game
    // ended borderless. A D3D12 title that really keeps exclusive still hides
    // the composition - a known limit until a title shows it.
    if (api != reshade::api::device_api::d3d11 || !mgpu::gpu1::dcomp_force_windowed()) return false;
    return mgpu::gpu1::dcomp_overlay_mode();
}
static bool on_create_swapchain(reshade::api::device_api api, reshade::api::swapchain_desc &desc, void *)
{
    if (!force_windowed_active(api) || !desc.fullscreen_state) return false;
    desc.fullscreen_state = false;
    const unsigned n = g_force_windowed_n.fetch_add(1) + 1;
    char l[360];
    snprintf(l, sizeof l,
             "[MGPU][R242] the game asked for an EXCLUSIVE FULLSCREEN D3D11 chain; created WINDOWED instead so the composed "
             "neural output can show (DcompOverlay=1%s). Its window already covers the monitor: borderless in effect. "
             "DcompForceWindowed=0 in mgpu.ini leaves the game's mode alone. (%u so far)",
             "", n);
    mgpu::diag::warn(l);
    return true;
}
static bool on_set_fullscreen_state(reshade::api::swapchain *swapchain, bool fullscreen, void *)
{
    reshade::api::device *dev = (swapchain != nullptr) ? swapchain->get_device() : nullptr;
    if (fullscreen && dev != nullptr && force_windowed_active(dev->get_api()))
    {
        const unsigned n = g_force_windowed_n.fetch_add(1) + 1;
        if (n <= 8u || (n % 100u) == 0u)
        {
            char l[300];
            snprintf(l, sizeof l, "[MGPU][R242] the game asked to enter EXCLUSIVE FULLSCREEN (set_fullscreen_state); refused, "
                                  "the chain stays windowed so the composed output can show. (%u so far)", n);
            mgpu::diag::warn(l);
        }
        return true;   // prevent
    }
    // R277: capped like the R242 lines. RE4 called SetFullscreenState every
    // frame: 5156 observe lines in two minutes, one log post per frame on the
    // game thread (G1).
    static std::atomic<unsigned> s_observe_n{0};
    const unsigned on = s_observe_n.fetch_add(1) + 1;
    if (on <= 8u || (on % 100u) == 0u)
    {
        char l[240];
        snprintf(l, sizeof l, fullscreen ? "[MGPU][R241] set_fullscreen_state -> EXCLUSIVE FULLSCREEN: the composed neural output will not be visible from here (%u so far)"
                                         : "[MGPU][R241] set_fullscreen_state -> windowed: the composed neural output can be visible again (%u so far)", on);
        mgpu::diag::info(l);
    }
    return false;   // observe only
}

// HL1: the HUD-less scene texture, same route as the motion vectors.
static void mgpu_hud_transport_hook(void *cmd_list_native, unsigned long long resource)
{
    mgpu::gpu1::stream_hud_copy(cmd_list_native, resource);
}

static bool ex_is_game_device(reshade::api::device *d);   // EX1 (IN90), defined below

static void on_init_swapchain(reshade::api::swapchain *swapchain, bool resize)
{
    if (swapchain != nullptr && ex_is_game_device(swapchain->get_device()))   // EX1 (IN90): a game chain is alive
        mgpu::gpu1::ex_note_chain(reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())),
                                  swapchain->get_hwnd(), true, resize);
    if (swapchain != nullptr)   // SH1: the bridge's chain is the one on the selected bridge card
    {
        reshade::api::device *bd = swapchain->get_device();
        if (bd != nullptr && bd->get_api() == reshade::api::device_api::d3d12)
        {
            mgpu::adapter::selection_result bsel;
            mgpu::adapter::get_selection(bsel);
            auto *bd12 = reinterpret_cast<ID3D12Device *>(static_cast<uintptr_t>(bd->get_native()));
            if (bd12 != nullptr && bsel.valid)
            {
                const LUID bl = bd12->GetAdapterLuid();
                if (bl.LowPart == bsel.selected_luid.LowPart && bl.HighPart == bsel.selected_luid.HighPart &&
                    !(bsel.game_luid_known && bl.LowPart == bsel.game_luid.LowPart && bl.HighPart == bsel.game_luid.HighPart))
                {
                    // SH1: once, read-only - how Steam hooks Present on this chain.
                    mgpu::steam_hooks::report(reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())));
                }
            }
        }
    }
    // DX11 probe: a D3D11 game swap chain only (the bridge's own chain is
    // D3D12). Reads Dx11Probe once; off = one ini read, then one load.
    if (swapchain != nullptr)
    {
        if (reshade::api::device *pd = swapchain->get_device())
        {
            if (pd->get_api() == reshade::api::device_api::d3d11)
            {
                const reshade::api::resource bb0 = swapchain->get_back_buffer(0);
                const reshade::api::resource_desc bd0 = pd->get_resource_desc(bb0);
                mgpu::dx11probe::init(
                    reinterpret_cast<void *>(static_cast<uintptr_t>(pd->get_native())),
                    reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())),
                    bd0.texture.width, bd0.texture.height, (unsigned)bd0.texture.format);
                // R227: the DX11 producer. Off unless DX11=1 (one ini read, then one
                // load). A second D3D11 chain after it is up is a rebuild.
                if (mgpu::dx11producer::on())
                    mgpu::dx11producer::on_chain_rebuilt(bd0.texture.width, bd0.texture.height,
                                                         (unsigned)bd0.texture.format);
                else
                    mgpu::dx11producer::init(
                        reinterpret_cast<void *>(static_cast<uintptr_t>(pd->get_native())),
                        reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())),
                        bd0.texture.width, bd0.texture.height, (unsigned)bd0.texture.format);
                // R231: the GAME's HWND for DirectComposition (V49), as the D3D12
                // path does below once the chain is proved to be the game's. On
                // D3D11 the proof is the producer being up on this chain. Without
                // this, TR-8 fell back to the bridge's own window ("the game's HWND
                // was never seen") and the NR output was not seen on screen.
                // R273: the game's HWND before anything latches the composition
                // mode - the gate now reads which card the window's display is on.
                if (mgpu::dx11producer::on()) { if (void *ghwnd0 = (void *)swapchain->get_hwnd()) mgpu::gpu1::set_game_hwnd(ghwnd0); }
                if (mgpu::dx11producer::on()) note_game_fullscreen(swapchain, "D3D11 game chain at init");   // R241d
                mgpu::mvec_census::init(bd0.texture.width, bd0.texture.height);   // R253: off unless MVecCensus=1
                if (mgpu::dx11producer::on() && mgpu::gpu1::dcomp_overlay_mode())
                {
                    if (void *ghwnd = (void *)swapchain->get_hwnd())
                        mgpu::gpu1::set_game_hwnd(ghwnd);
                }
            }
            else if (pd->get_api() == reshade::api::device_api::d3d12)
            {
                {   // R279: the texture census instrument, off unless TexCensus=1
                    const reshade::api::resource bb12 = swapchain->get_back_buffer(0);
                    const reshade::api::resource_desc bd12 = pd->get_resource_desc(bb12);
                    mgpu::tex_census::init(reinterpret_cast<void *>(static_cast<uintptr_t>(pd->get_native())), bd12.texture.width, bd12.texture.height);
                    // R280: the virtual velocity target - off on MVecExtractOff=1 / MVecLearned=99, inert on a contract
                    // R280f: only on the GAME's D3D12 chain. SK-R1: on Skyrim (D3D11) the bridge's own
                    // D3D12 swapchain on GPU 1 (1280x720) armed it. A chain whose adapter is not the
                    // known game adapter is the bridge's; an unknown game adapter is not a reason to skip.
                    bool r280_game_chain = true;
                    {
                        mgpu::adapter::selection_result sel280;
                        mgpu::adapter::get_selection(sel280);
                        if (sel280.game_luid_known)
                            if (auto *d280 = reinterpret_cast<ID3D12Device *>(static_cast<uintptr_t>(pd->get_native())))
                            {
                                const LUID l280 = d280->GetAdapterLuid();
                                r280_game_chain = (l280.LowPart == sel280.game_luid.LowPart && l280.HighPart == sel280.game_luid.HighPart);
                            }
                    }
                    if (r280_game_chain)
                        mgpu::mvec_extract::init(reinterpret_cast<void *>(static_cast<uintptr_t>(pd->get_native())), bd12.texture.width, bd12.texture.height);
                    else
                    {   // R280g: never silent - a wrong provisional LUID would otherwise read as a title with no source
                        char l280[200];
                        snprintf(l280, sizeof l280, "[MGPU][R280] D3D12 chain %ux%u is not on the game's adapter (R280f): not armed here.", bd12.texture.width, bd12.texture.height);
                        mgpu::diag::info(l280);
                    }
                }
                // R277: the D3D12 tap key, read once per game chain. Off = 0.
                const int t = mgpu::gpu1::ui_ini_read("MVecTap", 0);
                g_mvec_tap12 = (t == 1 || t == 2) ? t : 0;
                if (g_mvec_tap12 != 0)
                    mgpu::diag::warn(g_mvec_tap12 == 2
                        ? "[MGPU][R277] MVecTap=2 on a D3D12 chain: the census candidate is copied at finish_effects when no barrier delivered it, before-state ASSUMED common. Off by default."
                        : "[MGPU][R277] MVecTap=1 on a D3D12 chain: the census candidate is copied at finish_effects when no barrier delivered it, before-state ASSUMED shader_resource. Off by default.");
            }
        }
    }
    // The only place the bridge thread is started - see the note above
    // on_init_device. This event fires on the real render device, after
    // the probe cycles are over, so the thread is never alive inside an
    // add-on unload window. Started before on_swapchain so the thread is
    // already waiting when the selection is decided.
    mgpu::worker::ensure_started();
    // The swapchain's device is the authoritative game render device. Its
    // LUID overrides the provisional init_device value and runs the
    // one-shot selection (or a terminal refusal) - see adapter.cpp.
    mgpu::adapter::on_swapchain(swapchain, resize);

    // P9.1. The presented size, handed to the probe so its candidate size band
    // is a fraction of the user's resolution rather than a pixel count somebody
    // guessed. Read here and not at the first frame because a filter that is
    // wrong for the first few hundred resources is a filter that missed the
    // engine's startup allocations, which is when scene buffers are created.
    //
    // R33 DEFECT. THIS WAS UNFILTERED AND IT SILENTLY BROKE THE SIZE BAND.
    // init_swapchain fires for BOTH runtimes in this process, and the bridge's
    // own present chain is 1280x720. It came up after the game's, so the band
    // ended up a fraction of 1280x720 instead of the game's 2560x1440 - and
    // 1664x936 scene depth is 1.69x the area of 1280x720, which the band's
    // upper bound (1.05x) then REJECTS. The lane's candidates survived only
    // because they were catalogued before the bridge chain existed; anything
    // created after it was dropped, silently, and the R33 turn-open test that
    // asks in_scene_band per clear returned false for every frame of a whole
    // run. That is what a wrong filter looks like: not an error, an absence.
    //
    // The fix is the check note_frame twelve lines below has always had. When
    // the game's LUID is not yet known nothing is passed at all, which leaves
    // the band at its permissive fallback (w>=640 && h>=360) - being late with
    // the real size costs a few loose candidates; being wrong about it costs
    // the ones that matter.
    if (swapchain != nullptr)
    {
        if (reshade::api::device *sd = swapchain->get_device())
        {
            mgpu::adapter::selection_result ssel;
            mgpu::adapter::get_selection(ssel);
            bool sc_is_game = false;
            if (ssel.game_luid_known && sd->get_api() == reshade::api::device_api::d3d12)
            {
                if (auto *sd12 = reinterpret_cast<ID3D12Device *>(sd->get_native()))
                {
                    // SL1. Stored, not queried here: the census line wants
                    // both devices and this is the side that can see the
                    // game's. No reference is taken.
                    mgpu::slprobe::note_game_device(sd12);

                    const LUID sl = sd12->GetAdapterLuid();
                    sc_is_game = (sl.LowPart == ssel.game_luid.LowPart &&
                                  sl.HighPart == ssel.game_luid.HighPart);
                    if (sc_is_game)
                    {
                        mgpu::gpu1::note_game_d3d12();   // R282: one store; read once by the probe's scene-hold decision
                    }
                }
            }
            const reshade::api::resource bb = swapchain->get_back_buffer(0);
            // V49. The GAME's HWND, for DirectComposition to bind a topmost
            // visual to. Taken HERE because this is the one place that has
            // already proved, by LUID, that this swapchain is the game's and
            // not the bridge's own - so it is authoritative rather than a
            // window we went looking for.
            //
            // GATED. In mode 0 not one instruction of this runs: the ini read
            // is the whole cost of the ghost existing, and that read is the
            // same one the present chain and the window creation already do.
            if (sc_is_game) { if (void *ghwnd0 = (void *)swapchain->get_hwnd()) mgpu::gpu1::set_game_hwnd(ghwnd0); }   // R273: before the latch
            if (sc_is_game) note_game_fullscreen(swapchain, resize ? "D3D12 game chain at resize" : "D3D12 game chain at init");   // R241d
            if (sc_is_game && mgpu::gamepresent::on())   // GP1 (experiment, GamePresentSkip=1)
                mgpu::gamepresent::attach(reinterpret_cast<IUnknown *>(static_cast<uintptr_t>(swapchain->get_native())));
            if (sc_is_game && mgpu::gpu1::dcomp_overlay_mode())
            {
                if (void *ghwnd = (void *)swapchain->get_hwnd())
                    mgpu::gpu1::set_game_hwnd(ghwnd);
            }

            if (sc_is_game && bb.handle != 0)
            {
                const reshade::api::resource_desc bd = sd->get_resource_desc(bb);
                mgpu::probe::note_scene_size(bd.texture.width, bd.texture.height);
            }
        }
    }

    // P9.1. The probe's one-shot init, here rather than in DllMain: this is a
    // render thread with the loader lock released, so the ini read is a plain
    // file read and register_event is on the thread ReShade raises events on.
    // Guarded because init_swapchain fires again on resize, and re-reading the
    // ini there would silently undo a toggle made in the overlay.
    {
        static bool probe_started = false;
        if (!probe_started)
        {
            probe_started = true;

            // ---- R78: INSTALL THE HOOK BEFORE THE FIRST set_mode ----
            //
            // The only ordering requirement in this block. The probe LATCHES
            // its mvec lane on when a hook is installed, and that latch is
            // read INSIDE set_mode - so a hook installed afterwards would
            // leave the lane at whatever the ini asked for, and the latch
            // would not take effect until the next mode change, which may
            // never come.
            //
            // Unconditional, and deliberately not gated on the ini here: that
            // would mean reading the same key in two files and being able to
            // disagree with ourselves about it. The hook is inert unless
            // MVec=3 and the stream is armed.
            mgpu::probe::set_mvec_hook(&mgpu_mvec_transport_hook);

            mgpu::probe::set_mode(mgpu::probe::mode_from_ini());
            mgpu::hudprobe::set_copy_hook(&mgpu_hud_transport_hook);   // HL1
            mgpu::hudprobe::start();   // HUD1/HL1: off unless HudProbe=1 or HudLess=1

            // ---- R101: THE NGX TAP, INSTALLED ON THE SAME ONE-SHOT ----
            //
            // After mode_from_ini, because that call is what parses the ini
            // and therefore what Calib= has been read by. Installing here
            // rather than in DllMain matters for the same reason the probe's
            // init does: the loader lock is released on this thread, and
            // walking every module's import table under the loader lock is
            // how you deadlock a game at startup.
            //
            // Calib=0 returns immediately and touches nothing.
            mgpu::calibrator::set_upscaler_tap(mgpu::probe::upscaler_tap());   // UT1: before install, which scans
            mgpu::calibrator::install(mgpu::probe::calib_mode());
            mgpu::calibrator::set_jitter_mode(mgpu::probe::jitter_mode());

            // R106. The SAME transport hook the probe uses - one copy path,
            // two possible triggers, so the two can be compared directly
            // instead of being two different pieces of code.
            mgpu::calibrator::set_mvec_hook(&mgpu_mvec_transport_hook);
            mgpu::calibrator::set_mvec_hook_d3d11(&mgpu_mvec_transport_hook_d3d11);   // R232
            mgpu::calibrator::set_eval_copy(mgpu::probe::eval_copy_mode());
            mgpu::calibrator::set_sf_path(mgpu::probe::sf_path_mode());   // R180
        }
    }
}

// ---- P1.6: what is actually painted on each runtime ----
//
// INCIDENT 6, and the cheapest one to have prevented. The bridge window showed
// the neural output with the colours destroyed - psychedelic banding over
// black - and three separate code hypotheses were formed and shipped against
// it. None was the cause. gpu1.ini, the preset ReShade assigns to the BRIDGE
// runtime, still carried "Techniques=Lumenite_QuantMotion@lumenite_QuantMotion.fx"
// with "DEBUG_FLOW=1" from an earlier debugging session. A motion-flow debug
// view was being drawn on top of every neural frame, and nothing in any log
// said so.
//
// The instrument could not see the one thing that was wrong, because the run
// CONFIGURATION - which preset each runtime loaded, and which techniques it
// enabled - was never recorded anywhere. A bisect run under a contaminated
// preset returns a confident, correctly-formatted, wrong answer, which is the
// section 00 failure shape exactly.
//
// So both runtimes now state, once each, the preset they loaded and every
// technique enabled in it. After this, "something was painted over the output"
// is a line in the log rather than a hypothesis about our code.
//
// The technique list is not read on the first event: at that point effects may
// still be compiling and an empty list would be recorded as "nothing enabled",
// which is the same wrong answer in a different costume. The read is retried
// until the runtime enumerates at least one technique, and if it never does,
// THAT is said explicitly instead.
namespace
{
    struct preset_probe
    {
        bool done = false;
        unsigned attempts = 0;
        char names[900] = {};
        size_t used = 0;
        unsigned enabled = 0;
        unsigned total = 0;

        // ---- R137: THE TECHNIQUE LANE, WHICH WAS DOCUMENTED AND NEVER EMITTED ----
        //
        // assets/README.txt has told users since 0.2.0 to check a line reading
        //
        //   [MGPU][R53] TECHNIQUE LANE: ... TAP = ON
        //
        // and to treat TAP = ABSENT as "mgpu_depth_tap.fx is not in the shader
        // path or failed to compile, and with Depth=1 the bridge will never
        // arm". THAT LINE HAS NEVER EXISTED. It appears in no log this project
        // has collected - not 007 First Light on either driver, not Lunar
        // Eclipse, not Resonance. A user was asked for it twice during issue 15
        // triage and answered, correctly, with ReShade's own "Successfully
        // compiled" message, because that was the only evidence available to
        // him. Compiled is not enabled, and enabled is not "ReShade bound a
        // depth buffer" - three different claims, and the log could only make
        // the first.
        //
        // The enumeration needed to answer it was already here: P1.6 walks
        // every technique with its effect name. It was only ever asked which
        // ones were ENABLED, and it discarded everything else.
        //
        // THREE STATES, NOT TWO. The README described ON and ABSENT. OFF is
        // real and is a different fault: the add-on enables this technique
        // itself, so present-but-off means that did not happen, which is a
        // bridge problem rather than an install problem. Collapsing it into
        // ABSENT would send the reader to re-check a file that is already in
        // the right place.
        bool tap_present = false;
        bool tap_enabled = false;
    };

    // The effect that carries the depth tap. Matched on the effect name rather
    // than the technique name because the technique can be renamed inside the
    // file without the install instructions changing.
    constexpr const char *TAP_EFFECT = "mgpu_depth_tap";

    void technique_cb(reshade::api::effect_runtime *rt,
                      reshade::api::effect_technique tech, void *user)
    {
        preset_probe *p = static_cast<preset_probe *>(user);
        ++p->total;

        // R137. The effect name is read for EVERY technique now, enabled or
        // not. The tap has to be findable while it is switched off - that is
        // the state the old two-valued line could not express - and the early
        // return below used to discard the name before anything looked at it.
        char tn[128] = {}; size_t tns = sizeof tn - 1;
        rt->get_technique_name(tech, tn, &tns);
        char en[128] = {}; size_t ens = sizeof en - 1;
        rt->get_technique_effect_name(tech, en, &ens);

        const bool is_tap = (std::strstr(en, TAP_EFFECT) != nullptr) ||
                            (std::strstr(tn, TAP_EFFECT) != nullptr);
        if (is_tap)
        {
            p->tap_present = true;
            if (rt->get_technique_state(tech)) p->tap_enabled = true;
        }

        if (!rt->get_technique_state(tech)) return;
        ++p->enabled;

        const int wrote = snprintf(p->names + p->used, sizeof p->names - p->used,
                                   "%s%s@%s", (p->used != 0) ? ", " : "", tn, en);
        if (wrote > 0 && (size_t)wrote < sizeof p->names - p->used)
            p->used += (size_t)wrote;
    }

    // R142. Where OUR mgpu_depth_tap.fx actually is. The add-on sits beside
    // dxgi.dll, which sits beside the executable, so the add-on's folder is
    // also the game's - and the shipped layout puts the tap under
    // reshade-shaders\Shaders\ inside it. Derived rather than assumed,
    // because the whole point of [R142] is to print a path the reader can
    // compare against their own.
    //
    // Never writes anything. Returns false if the module path cannot be split,
    // and the caller prints that rather than an empty string that would read
    // as a real answer.
    bool tap_shader_dir(char *out, size_t out_n)
    {
        if (out == nullptr || out_n < 8) return false;
        out[0] = '\0';

        wchar_t mod[MAX_PATH * 2] = {};
        const DWORD n = GetModuleFileNameW(mgpu::module_handle(), mod, MAX_PATH * 2);
        if (n == 0 || n >= MAX_PATH * 2) return false;

        wchar_t *slash = wcsrchr(mod, L'\\');
        if (slash == nullptr) return false;
        *(slash + 1) = L'\0';

        char dir[MAX_PATH * 2] = {};
        if (WideCharToMultiByte(CP_UTF8, 0, mod, -1, dir, (int)sizeof dir,
                                nullptr, nullptr) == 0)
            return false;

        snprintf(out, out_n, "%sreshade-shaders\\Shaders\\", dir);
        return out[0] != '\0';
    }

    // `tag` is "GAME" or "BRIDGE". Two independent probes, because the two
    // runtimes load different presets and either one can change what is on
    // screen.
    void log_preset_once(reshade::api::effect_runtime *runtime, const char *tag,
                         preset_probe &p)
    {
        if (p.done) return;
        ++p.attempts;

        p.used = 0; p.enabled = 0; p.total = 0; p.names[0] = '\0';
        runtime->enumerate_techniques(nullptr, technique_cb, &p);

        // Still compiling: say nothing yet rather than record an empty list as
        // a fact. 900 events is roughly fifteen seconds at 60 fps, comfortably
        // past shader compilation on this rig.
        if (p.total == 0 && p.attempts < 900) return;
        p.done = true;

        char preset[512] = {}; size_t ps = sizeof preset - 1;
        runtime->get_current_preset_path(preset, &ps);

        char line[1600];
        if (p.total == 0)
            snprintf(line, sizeof line,
                     "[MGPU][P1.6] %s runtime preset=\"%s\" - NO TECHNIQUES ENUMERATED after %u "
                     "frames. Either the preset is empty or its effects failed to compile. "
                     "Nothing is being drawn on this runtime.",
                     tag, preset, p.attempts);
        else
            snprintf(line, sizeof line,
                     "[MGPU][P1.6] %s runtime preset=\"%s\" | %u of %u techniques ENABLED%s%s. "
                     "This line exists because a stale gpu1.ini once drew a motion-flow debug "
                     "view over the neural output and three code hypotheses were spent on it. "
                     "If anything unexpected is listed here, what is on screen is not what this "
                     "add-on produced.",
                     tag, preset, p.enabled, p.total,
                     (p.enabled != 0) ? ": " : "",
                     (p.enabled != 0) ? p.names : "");
        mgpu::diag::info(line);

        // ---- R137 / R142: THE LINE THE README HAS ALWAYS PROMISED ----
        //
        // Emitted per runtime, right after P1.6, from the same enumeration.
        //
        // R142. UNTIL 0.2.3 THIS LINE DID NOT SAY WHICH RUNTIME GOVERNS DEPTH,
        // and that cost a user several days. Both lines print. The BRIDGE one
        // called its own OFF state "a bridge fault" - which it is not, because
        // the bridge runtime has no depth buffer to tap and its tap state
        // cannot affect whether anything arms - so the reader chased the
        // runtime that cannot matter while the GAME line sat beside it holding
        // the real answer. Every branch now names its runtime and what that
        // runtime governs.
        const bool is_game_rt = (std::strcmp(tag, "GAME") == 0);
        const char *tap = p.tap_present ? (p.tap_enabled ? "ON" : "OFF")
                                        : "ABSENT";

        // R145. THE PUSH THAT USED TO BE HERE IS GONE, AND THIS NOTE IS WHY.
        //
        // R142 sent the idle screen its tap state from this spot. It is the
        // wrong spot: log_preset_once is one-shot on p.done and fires at the
        // FIRST non-empty enumeration, which is before probe::tech_scan has
        // had a chance to self-enable the technique. Measured 2026-09-16 on
        // Resonance - [R53] below printed TAP = OFF for a tap that was
        // present, compiled and working, and the screen would have shown
        // ERROR 203 for the whole session on the strength of it.
        //
        // The live value is pushed every frame from on_finish_effects instead,
        // beside the depth_source() call that maintains it. The R53 line here
        // still reports this snapshot, because a snapshot is the honest thing
        // for a line that says "at the moment the effects settled".

        char t53[2200];   // R142: longest branch measured at 743 with the prefix.
        snprintf(t53, sizeof t53,
                 "[MGPU][R53] TECHNIQUE LANE: %s runtime | %u technique(s) enumerated | "
                 "TAP = %s. %s%s",
                 tag, p.total, tap,
                 is_game_rt
                     ? "THIS IS THE RUNTIME THAT GOVERNS DEPTH - it owns the game's depth "
                       "buffer, and mgpu_depth_tap.fx can only supply depth from here. "
                     : "THIS RUNTIME DOES NOT GOVERN DEPTH. The bridge has no depth buffer "
                       "to tap, the add-on's self-enable deliberately does not run here, and "
                       "nothing this line says about the tap can affect whether the stream "
                       "arms. It is printed so a reader can see it was checked, not because "
                       "it is a fault. ",
                 p.tap_present
                     ? (p.tap_enabled
                            ? "mgpu_depth_tap.fx is compiled AND its technique is enabled. "
                              "THIS DOES NOT PROVE DEPTH IS BOUND: the tap keeps ReShade's "
                              "depth buffer alive, and whether ReShade picked the right one "
                              "is a separate question the [R63] line answers."
                            : "mgpu_depth_tap.fx IS present and compiled, and its technique "
                              "is SWITCHED OFF. R191: THIS DOES NOT PREDICT WHETHER DEPTH "
                              "BINDS AND IT IS NOT A FAULT. Runs that transport depth on "
                              "every frame read OFF here - Battlefield 6 and RoboCop Rogue "
                              "City both did, with arm held 0 frames and zero invalid seals. "
                              "This line was previously worded as though present-but-off on "
                              "the GAME runtime meant the self-enable had failed; it was "
                              "chased as the cause on three separate triages in one week and "
                              "was the cause of none of them. [R63] is the line that says "
                              "whether depth is bound. On the bridge runtime OFF is the "
                              "shipped state - gpu1.ini ships with an empty Techniques= on "
                              "purpose.")
                     : "NO technique from mgpu_depth_tap.fx was enumerated on this runtime. "
                       "DO NOT ASSUME THE FILE IS MISSING - the more common cause by far is "
                       "that this runtime's EffectSearchPaths does not reach the folder the "
                       "file is in. The [R142] line below prints both paths. R137: a log "
                       "without this line is from an older build, not a missing tap.");
        mgpu::diag::info(t53);

        // ---- R142: READ THEIR CONFIG AND SAY WHAT IS ACTUALLY WRONG ----
        //
        // READ ONLY, AND THAT IS A DECISION RATHER THAN A LIMITATION. A
        // working ReShade.ini belongs to the user and this project does not
        // rewrite it behind their back. What this removes is the guesswork
        // from the fault that has cost the most support time: the GAME runtime
        // searching a folder the tap is not in, while the file sits exactly
        // where the install guide put it.
        //
        // Runs only when the GAME runtime came up without the tap, so a
        // healthy install pays one strcmp for it and nothing else.
        if (is_game_rt && !p.tap_present)
        {
            char paths[1024] = {};
            size_t pn = sizeof paths - 1;
            const bool got = reshade::get_config_value(runtime, "GENERAL",
                                                       "EffectSearchPaths", paths, &pn);

            char want[MAX_PATH * 2] = {};
            const bool know = tap_shader_dir(want, sizeof want);

            // Worst case measured at ~2250: 700 of fixed text plus a 1023-byte
            // path list plus a 520-byte folder. Sized past it rather than to
            // it, because the one line that explains the whole fault is the
            // last line that should ever truncate.
            char r142[3400];
            snprintf(r142, sizeof r142,
                     "[MGPU][R142] ERROR 204 - THE GAME RUNTIME CANNOT SEE THE TAP. Its "
                     "EffectSearchPaths = %s | mgpu_depth_tap.fx ships at %s | THE FIX: add "
                     "that folder to EffectSearchPaths in the ReShade.ini beside the game "
                     "executable and relaunch - for a default install that is "
                     "EffectSearchPaths=.\\reshade-shaders\\Shaders\\** (and the matching "
                     "TextureSearchPaths). WHY THIS IS NOT \"the file is missing\": the "
                     "BRIDGE runtime loads the same file through its own ReShade2.ini and is "
                     "unaffected, so every other line in this log looks healthy. Depth can "
                     "only come from the GAME runtime. With Depth=1 the stream holds at the "
                     "arm from here - it will not crash, it will not stop the game, and it "
                     "will not say anything further. The bridge window shows ERROR 204.",
                     got ? paths : "(could not be read)",
                     know ? want : "(could not resolve the add-on's folder)");
            mgpu::diag::error(r142);
        }
    }
}

#if defined(MGPU_HAVE_IMGUI)
// The panel. Drawn into the BRIDGE runtime's overlay - press Home over the
// bridge window to open it.
//
// Everything it touches goes through the plain-scalar accessors in
// gpu1_context.hpp, so this stays the only file that knows about both ReShade
// and the stream.
//
// Deliberately read-then-write, never read-modify-write across a frame: the
// callback runs on the presenting thread, the stream runs on the bridge thread,
// and holding a value across the gap is how a slider fights with a hotkey.
// ---- R153: IS THE GAME AT DLAA? ASK IT, DO NOT TELL THE USER TO ----
//
// The panel used to be able to say only what the two upscaling modes ARE. It
// could not say which one this title needs, so the honest options were a
// static line of advice under the radios - "use Experimental if you have DLAA"
// - or silence. Advice is the wrong instrument here for the same reason the
// old [C2-SR] refusal was: it states a rule and leaves the user to apply it to
// a fact only the add-on can see, and a rule that cannot be checked against
// the run is a rule nobody reports as wrong.
//
// The game declares the fact on every EvaluateFeature.
// DLSS.Render.Subrect.Dimensions against DLSS.Width/Height is render extent
// against display extent, the calibrator captures both (KEY_RENDER_EXT and
// KEY_DISPLAY_EXT), and R152 already decides whether R is inheritable from
// exactly this comparison. So the panel reads the same fact from the same
// table and CANNOT disagree with the refusal - one fact, two readers.
//
// THREE ANSWERS, AND THE THIRD IS NOT A GUESS:
//    1  render == display. The game is at native or DLAA, Native Upscaling has
//       nothing to inherit, and R152 will refuse it. Say so.
//    0  render <  display. The game is upscaling; Native Upscaling is correct
//       and the panel stays quiet. Silence is the right output here - a line
//       that does not apply is what trains people past the coloured text.
//   -1  NO ANSWER. Calib=0, or nothing captured yet because the game has not
//       evaluated DLSS. Also the case on a title with no DLSS at all. The
//       panel says nothing: reporting "not DLAA" from an absent table is the
//       empty-list-recorded-as-a-fact mistake, and it would contradict the
//       refusal on a Calib=0 run where the buffer extent is all R152 has.
//
// Called only while the panel is drawn, so the read costs nothing on the
// present path. Live rather than latched on purpose: a preset change mid-run
// moves render_w within a frame, and the header two boxes down already tracks
// state that way.
// R171. The game's own DLSS mode, by the NGX PerfQuality value the calibrator
// already captures. Named here because a person can check "Quality" against
// their own game menu and cannot check "perf_quality=2" against anything.
static const char *mgpu_dlss_mode_name(int q)
{
    switch (q)
    {
    case 0: return "Max Perf";
    case 1: return "Balanced";
    case 2: return "Quality";
    case 3: return "Ultra Perf";
    case 4: return "Ultra Quality";
    case 5: return "DLAA";
    default: return nullptr;
    }
}

static int mgpu_game_is_native(int *out_quality = nullptr)
{
    if (out_quality != nullptr) *out_quality = -1;
    mgpu::calibrator::table t{};
    if (!mgpu::calibrator::read(t)) return -1;
    if (out_quality != nullptr && (t.have & mgpu::calibrator::KEY_QUALITY) != 0u)
        *out_quality = (int)t.perf_quality;
    if ((t.have & mgpu::calibrator::KEY_RENDER_EXT)  == 0u) return -1;
    if ((t.have & mgpu::calibrator::KEY_DISPLAY_EXT) == 0u) return -1;
    if (t.render_w == 0u || t.render_h == 0u ||
        t.display_w == 0u || t.display_h == 0u) return -1;

    // The same STRICTLY-SMALLER test R152 uses to decide inheritability, so
    // the two can never answer differently on the same table.
    return (t.render_w < t.display_w && t.render_h < t.display_h) ? 0 : 1;
}

// SC1/SP1: scaling controls. Drawn in the DLSS box under the SR mode choice
// (both the pre-run and the running view), not in the crowded left box.
// CS1: Custom scale's free percentage, right under Custom scale. Before this
// the free slider only existed in the running view's "Change quality or
// preset" section, so choosing Custom scale before a restart offered only the
// three DLSS steps. Writes SRScale with SRMvLowRes=1 together, as the mode
// buttons do. Read at the next start.
// UI7: the tooltip of the control just drawn, shown on hover even when it is
// greyed out. It wraps the control's call and returns what the control returned.
static bool g_anim_on = false;   // PA1: PanelAnimations, set by the panel wrapper each frame

// KS1: click a slider once, then LEFT / RIGHT nudge it one step at a time
// (held: repeats after 0.35 s). The selected slider gets a teal outline; a
// click anywhere else, or the slider not being drawn, lets it go. Keys come
// from the mod's keyboard hook (hotkeys::key_down), which still sees them
// while ReShade blocks the game's input under the panel. Int sliders step 1;
// float sliders step by their format's last decimal (%.2f -> 0.01).
static ImGuiID g_ks_id = 0;          // the selected slider
static bool    g_ks_seen = false;    // drawn this frame
static bool    g_ks_touch = false;   // a slider was clicked this frame
static int     g_ks_dir = 0;         // this frame's nudge: -1, 0, +1
// KS3: the nudge comes from COUNTING arrow presses in the keyboard hook (each
// key-down, Windows' own key repeat included), not from polling whether a key
// is held: IN71's test picked the slider with the hook installed and no nudge
// ever landed. A count is never stuck and never misses a short tap.
static unsigned g_ks_prev[3] = { 0, 0, 0 };
static unsigned g_ks_seen_n[3] = { 0, 0, 0 };   // presses while the current slider is picked
static unsigned g_ks_raw_n = 0;          // KS4: arrow presses seen in the key state (past ReShade's filter)
static bool     g_ks_from_raw = false;   // KS4: a nudge came from the key state
static void ks_release(const char *why);
static void ks_frame_begin()
{
    g_ks_seen = false; g_ks_touch = false;
    unsigned n[3];
    mgpu::hotkeys::arrow_counts(n);
    const int dl = (int)(n[0] - g_ks_prev[0]), dr = (int)(n[1] - g_ks_prev[1]), da = (int)(n[2] - g_ks_prev[2]);
    for (int i = 0; i < 3; ++i) g_ks_prev[i] = n[i];
    g_ks_dir = 0;
    // The panel was not drawn for a while (closed): arrows pressed in the game
    // meanwhile are not nudges, and the pick does not survive a close.
    static ULONGLONG last = 0;
    const ULONGLONG now = GetTickCount64();
    const bool gap = last != 0 && now - last > 250;
    last = now;
    if (gap && g_ks_id != 0) ks_release("the panel was closed");
    if (gap) return;
    // KS4: the second source - the keys' physical state, read past ReShade's
    // filter. A press edge is one step; held, it repeats after 350 ms every
    // 45 ms (6 s cutoff). Used for an arrow only while the hook has not
    // delivered any arrow press for a second, so the two never double up.
    static ULONGLONG hook_arrow_t = 0;
    if (da != 0) hook_arrow_t = now;
    const bool hook_quiet = now - hook_arrow_t > 1000;
    int raw_steps = 0;
    {
        static int held = 0;                 // -1 LEFT, +1 RIGHT, 0 none
        static ULONGLONG t0 = 0, next = 0;
        const bool l = mgpu::hotkeys::raw_key(VK_LEFT), r = mgpu::hotkeys::raw_key(VK_RIGHT);
        const bool mods = mgpu::hotkeys::raw_key(VK_CONTROL) || mgpu::hotkeys::raw_key(VK_MENU);
        const int d = (l == r || mods) ? 0 : (r ? 1 : -1);
        if (d != held)
        {
            held = d; t0 = now; next = now + 350;
            raw_steps = d;
            if (d != 0) ++g_ks_raw_n;
        }
        else if (d != 0 && now >= next && now - t0 < 6000)
        {
            next = now + 45;
            raw_steps = d;
        }
    }
    if (g_ks_id != 0)
    {
        g_ks_seen_n[0] += (unsigned)dl; g_ks_seen_n[1] += (unsigned)dr; g_ks_seen_n[2] += (unsigned)da;
        g_ks_dir = dr - dl;
        if (g_ks_dir == 0 && hook_quiet && raw_steps != 0) { g_ks_dir = raw_steps; g_ks_from_raw = true; }
        if (g_ks_dir > 20) g_ks_dir = 20;
        if (g_ks_dir < -20) g_ks_dir = -20;
    }
}
static void ks_frame_end()
{
    if (ImGui::IsMouseClicked(0) && !g_ks_touch && g_ks_id != 0) ks_release("a click somewhere else");
    else if (!g_ks_seen && g_ks_id != 0) ks_release("the slider was not drawn");
}
// After a slider: select on click, outline when selected, and the nudge.
// KS2: one line when a slider is picked (and when its first nudge lands), so a
// log shows whether the arrows reached it: the keyboard hook's state and how
// long ago it last saw a real key. At most 40 lines a run.
static int  g_ks_lines = 0;
static bool g_ks_nudged = false;
static int  g_ks_nudges = 0;   // KS3: applied while the current slider is picked
static void ks_note(const char *what)
{
    if (g_ks_lines >= 40) return;
    ++g_ks_lines;
    unsigned long long lk = 0;
    const bool hk = mgpu::hotkeys::kb_hook_state(lk);
    char l[260];
    if (lk == ~0ull)
        snprintf(l, sizeof l, "[MGPU][KS1] %s - keyboard hook %s, it has seen no real key yet.", what, hk ? "installed" : "NOT installed");
    else
        snprintf(l, sizeof l, "[MGPU][KS1] %s - keyboard hook %s, last real key %llu ms ago.", what, hk ? "installed" : "NOT installed", lk);
    mgpu::diag::info(l);
}
static int ks_after()
{
    const ImGuiID id = ImGui::GetItemID();
    if (ImGui::IsItemActivated())
    {
        if (g_ks_id != id)
        {
            if (g_ks_id != 0) ks_release("another slider was picked");
            g_ks_nudged = false; g_ks_nudges = 0; g_ks_raw_n = 0; g_ks_from_raw = false;
            for (int i = 0; i < 3; ++i) g_ks_seen_n[i] = 0;
            ks_note("slider picked for LEFT / RIGHT fine-tuning");
        }
        g_ks_id = id; g_ks_touch = true;
    }
    if (g_ks_id != id || id == 0) return 0;
    g_ks_seen = true;
    // KS4: an unmistakable "picked" mark - the thin teal outline vanished
    // against the teal theme (IN72: "the only way to know it is selected is
    // by pressing the mouse down"). A thick frame with a light fill - white
    // since IN74 (asked for; amber in IN73).
    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(a.x - 2.0f, a.y - 2.0f), ImVec2(b.x + 2.0f, b.y + 2.0f), IM_COL32(255, 255, 255, 26), 3.0f);
    dl->AddRect(ImVec2(a.x - 2.0f, a.y - 2.0f), ImVec2(b.x + 2.0f, b.y + 2.0f), IM_COL32(255, 255, 255, 255), 3.0f, 0, 2.5f);   // PO4: white, as asked
    if (ImGui::IsItemActive()) return 0;   // still held with the mouse
    if (g_ks_dir != 0) ++g_ks_nudges;
    return g_ks_dir;
}
static void ks_release(const char *why)
{
    if (g_ks_lines < 40)
    {
        ++g_ks_lines;
        char l[300];
        snprintf(l, sizeof l, "[MGPU][KS1] slider let go (%s): while it was picked the keyboard hook saw %u LEFT, %u RIGHT "
                 "(%u arrow presses in all, the rest with CTRL/ALT), the key state saw %u arrow press(es); %d nudge(s) "
                 "applied%s.", why, g_ks_seen_n[0], g_ks_seen_n[1], g_ks_seen_n[2], g_ks_raw_n, g_ks_nudges,
                 g_ks_from_raw ? " (some from the key state)" : "");
        mgpu::diag::info(l);
    }
    g_ks_id = 0;
}
static bool ui_slider_int(const char *label, int *v, int lo, int hi, const char *fmt = "%d", ImGuiSliderFlags fl = 0)
{
    bool ch = ImGui::SliderInt(label, v, lo, hi, fmt, fl);
    const int d = ks_after();
    if (d != 0 && !g_ks_nudged) { g_ks_nudged = true; ks_note("first arrow-key nudge applied"); }
    if (d != 0)
    {
        const int nv = (*v + d < lo) ? lo : (*v + d > hi) ? hi : *v + d;
        if (nv != *v) { *v = nv; ch = true; }
    }
    return ch;
}
static bool ui_slider_float(const char *label, float *v, float lo, float hi, const char *fmt = "%.3f", ImGuiSliderFlags fl = 0)
{
    bool ch = ImGui::SliderFloat(label, v, lo, hi, fmt, fl);
    const int d = ks_after();
    if (d != 0 && !g_ks_nudged) { g_ks_nudged = true; ks_note("first arrow-key nudge applied"); }
    if (d != 0)
    {
        float step = (hi - lo) / 100.0f;
        if (fmt != nullptr)
            if (const char *dot = strstr(fmt, "%."))
                if (dot[2] >= '0' && dot[2] <= '9' && dot[3] == 'f')
                { step = 1.0f; for (int i = 0; i < dot[2] - '0'; ++i) step *= 0.1f; }
        float nv = *v + (float)d * step;
        nv = (float)((double)lround((double)nv / step) * step);   // land on the grid the label shows
        if (nv < lo) nv = lo;
        if (nv > hi) nv = hi;
        if (nv != *v) { *v = nv; ch = true; }
    }
    return ch;
}
// HK15: text with the CURRENT hotkeys in it (tips and notes used to name the
// defaults, wrong once a key was rebound). A small ring of buffers, panel only.
static const char *tipf(const char *fmt, ...)
{
    static char ring[6][640];
    static unsigned i = 0;
    char *b = ring[i++ % 6u];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, 640, fmt, ap);
    va_end(ap);
    return b;
}
static const char *hkn(unsigned a) { return mgpu::hotkeys::name_now(a); }
static bool ui_tip(bool r, const char *t)
{
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("%s", t);
    mgpu::anim::note_item(g_anim_on, r);   // PA1: the click ripple
    return r;
}

static int g_custom_pct = -1;
static bool draw_custom_scale_slider(const char *id)
{
    if (g_custom_pct < 0)
    {
        g_custom_pct = mgpu::gpu1::ui_ini_read("SRScale", 67);
        if (g_custom_pct < 33 || g_custom_pct > 90) g_custom_pct = 67;
    }
    bool wrote = false;
    if (ui_tip(ui_slider_int(id, &g_custom_pct, 33, 90, "%d%%"), "Neural rendering runs at this share of the display resolution and is\nenlarged back. Lower is faster; 85-90% keeps nearly all of NR's detail."))
    {
        mgpu::gpu1::ui_ini_write("SRScale", g_custom_pct);
        mgpu::gpu1::ui_ini_write("SRMvLowRes", 1);
        wrote = true;
    }
    ImGui::TextDisabled("Or any value 33-90%%. 85-90%% keeps nearly all of NR's detail.");
    // DR1: dynamic neural resolution - the scale follows the load.
    {
        bool dr = mgpu::gpu1::ui_dr_on();
        // DR5/DR6: it measures frame generation's delivery - NVIDIA's or AMD's.
        const int dr_fg = mgpu::gpu1::ui_frame_gen();
        const bool dr_rc = mgpu::gpu1::ui_res_changed();   // RC1: no FG until restart
        const bool dr_usable = (dr_fg == 4 || dr_fg == 3) && !dr_rc;
        char idc[48]; snprintf(idc, sizeof idc, "Dynamic##dr%s", id);
        ImGui::BeginDisabled(!dr_usable);
        if (ImGui::Checkbox(idc, &dr)) mgpu::gpu1::ui_set_dr_on(dr);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Lowers the neural resolution when the neural card can't keep up\n"
                              "and raises it again when there is room (NVIDIA or AMD frame\n"
                              "generation). The scale above is where it starts.");
        if (!dr_usable)
        {
            ImGui::SameLine();
            ImGui::TextDisabled(dr_rc ? "Needs frame generation - off until the game restarts (resolution changed)."
                                      : "Needs NVIDIA or AMD frame generation - fixed scale above in use.");
        }
        if (dr && dr_usable)
        {
            const float now = mgpu::gpu1::ui_dr_now();
            const float busy = mgpu::gpu1::ui_dr_busy();
            ImGui::SameLine();
            if (now > 0.0f && busy >= 0.0f) ImGui::TextDisabled("now %.0f%% | neural card busy %.0f%%", now, busy);
            else if (now > 0.0f) ImGui::TextDisabled("now %.0f%%", now);
            // SM1: smoothness - how even the frame spacing must be.
            {
                float sdm = 0.0f, sdp = 0.0f; int hk = 0;
                if (mgpu::gpu1::ui_sm_spacing(&sdm, &sdp, &hk))
                    ImGui::TextDisabled("frame spacing varies +/-%.1f ms (%.0f%% of the gap), %d hitch%s in 2 s",
                                        sdm, sdp, hk, hk == 1 ? "" : "es");
                int sm = mgpu::gpu1::ui_sm_sens();
                ImGui::TextUnformatted("Smoothness");
                char ids[4][40];
                static const char *const kSm[4] = { "Off", "Relaxed", "Normal", "Strict" };
                for (int k = 0; k < 4; ++k)
                {
                    ImGui::SameLine();
                    snprintf(ids[k], sizeof ids[k], "%s##sm%d%s", kSm[k], k, id);
                    if (ImGui::RadioButton(ids[k], &sm, k)) mgpu::gpu1::ui_set_sm_sens(k);
                }
                if (ImGui::IsItemHovered() || ImGui::IsItemActive())
                    ImGui::SetTooltip("How even frames must arrive before the scale is kept or raised.\n"
                                      "Uneven spacing (the 140-200 bounce) lowers NR a step even when the\n"
                                      "average frame rate looks fine. Normal is set from your smooth vs\n"
                                      "uneven runs; strict reacts sooner, relaxed later, off ignores it.");
            }
            const char *dst = mgpu::gpu1::ui_dr_status();
            if (dst[0] != '\0')
            {
                if (strncmp(dst, "FG/present", 10) == 0) ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.30f, 1.0f), "%s", dst);
                else ImGui::TextDisabled("Holding: %s.", dst);
            }
            int lo = mgpu::gpu1::ui_dr_min(), hi = mgpu::gpu1::ui_dr_max();
            char idl[48]; snprintf(idl, sizeof idl, "Lowest##drl%s", id);
            if (ui_tip(ui_slider_int(idl, &lo, 33, 90, "%d%%"), "The lowest scale dynamic resolution may go down to.")) mgpu::gpu1::ui_set_dr_min(lo > hi ? hi : lo);
            char idh[48]; snprintf(idh, sizeof idh, "Highest##drh%s", id);
            if (ui_tip(ui_slider_int(idh, &hi, 33, 90, "%d%%"), "The highest scale it may go up to. The reduced textures are made at this\nsize, so raising it takes effect at the next start.")) mgpu::gpu1::ui_set_dr_max(hi < lo ? lo : hi);
            const int al = mgpu::gpu1::ui_dr_alloc();
            if (al > 0 && hi > al)
                ImGui::TextDisabled("Above %d%% after the next start.", al);
            // NB1: a ceiling on NR's own GPU time per real frame.
            int bud = mgpu::gpu1::ui_dr_budget();
            char idb[48]; snprintf(idb, sizeof idb, "NR time budget##drb%s", id);
            if (ui_tip(ui_slider_int(idb, &bud, 0, 30, bud == 0 ? "off" : "%d ms"),
                       "The most GPU time neural rendering alone may take per real frame on the\n"
                       "neural card. Over it, the scale steps down (2-6 points, 4 s apart); it steps\n"
                       "up only with 10% of the budget to spare. Off: the other rules alone."))
                mgpu::gpu1::ui_set_dr_budget(bud);
            if (bud > 0 && mgpu::gpu1::ui_nb_nr_ms() < 0.0f)   // NB3
                ImGui::TextDisabled("No NR timing yet - the budget acts once NR has been measured (GPU timestamps).");
        }
        ImGui::EndDisabled();
        {   // NB1: what the card spends, measured (GPU timestamps), whatever the settings.
            const float nrm = mgpu::gpu1::ui_nb_nr_ms(), fgm = mgpu::gpu1::ui_nb_fg_ms();
            if (nrm >= 0.0f || fgm >= 0.0f)
            {
                char nb[96] = "";
                if (nrm >= 0.0f && fgm >= 0.0f) snprintf(nb, sizeof nb, "GPU time per real frame: NR %.2f ms, FG stage %.2f ms", nrm, fgm);
                else if (nrm >= 0.0f) snprintf(nb, sizeof nb, "GPU time per real frame: NR %.2f ms", nrm);
                else snprintf(nb, sizeof nb, "GPU time per real frame: FG stage %.2f ms", fgm);
                ImGui::TextDisabled("%s", nb);
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Measured on the neural card with GPU timestamps.\n"
                                      "NR: its downscale and passes only.\n"
                                      "FG stage: every frame generation command in the neural stage's list -\n"
                                      "the generator's own evaluates plus the composition. Not the model's\n"
                                      "inference time alone, and not work a library queues elsewhere.");
            }
        }
    }
    return wrote;
}

static void draw_scaler_controls()
{
    int sc = mgpu::gpu1::ui_scaler();
    if (ui_tip(ImGui::RadioButton("Off##sc", &sc, 0), "No filter: Windows stretches the picture to the monitor as usual.")) mgpu::gpu1::ui_set_scaler(0);
    ImGui::SameLine();
    if (ui_tip(ImGui::RadioButton("Bilinear##sc", &sc, 1), "Plain smooth enlargement, no sharpening. The cheapest.")) mgpu::gpu1::ui_set_scaler(1);
    ImGui::SameLine();
    if (ui_tip(ImGui::RadioButton("FSR 1##sc", &sc, 2), "AMD FidelityFX Super Resolution 1: edge-aware enlargement with sharpening.")) mgpu::gpu1::ui_set_scaler(2);
    ImGui::SameLine();
    if (ui_tip(ImGui::RadioButton("NIS##sc", &sc, 3), "NVIDIA Image Scaling: edge-aware enlargement with sharpening.")) mgpu::gpu1::ui_set_scaler(3);
    int shp = mgpu::gpu1::ui_scaler_sharp();
    ImGui::BeginDisabled(sc < 2);
    if (ui_tip(ui_slider_int("Sharpness##sc", &shp, 0, 100, "%d%%"), "How much sharpening FSR 1 or NIS adds while enlarging.")) mgpu::gpu1::ui_set_scaler_sharp(shp);
    // MAS1: motion-adaptive sharpening (live).
    bool mas = mgpu::gpu1::ui_scaler_mas() != 0;
    if (ImGui::Checkbox("Less sharpening in motion##mas", &mas)) mgpu::gpu1::ui_set_scaler_mas(mas ? 1 : 0);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Sharpens still areas fully and fast-moving areas less, using the game's\n"
                          "motion vectors - calmer edges in motion, same detail when still.");
    if (mas)
    {
        int mm = mgpu::gpu1::ui_scaler_mas_motion();
        if (ui_tip(ui_slider_int("Sharpening kept in motion##mas", &mm, 0, 100, "%d%%"), "The share of the sharpening kept on fast-moving areas.\nStill areas always get all of it."))
            mgpu::gpu1::ui_set_scaler_mas_motion(mm);
    }
    ImGui::EndDisabled();
    // NH1: NIS in half precision (live).
    ImGui::BeginDisabled(sc != 3);
    bool hp = mgpu::gpu1::ui_scaler_half() != 0;
    if (ImGui::Checkbox("NIS half precision##nish", &hp)) mgpu::gpu1::ui_set_scaler_half(hp ? 1 : 0);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Runs NIS with 16-bit math instead of 32-bit, which can save a little time\n"
                          "on the neural card (the saving is small). Off keeps full precision;\n"
                          "on can, rarely, show faint banding in smooth gradients such as sky or fog.\n"
                          "The first time it is turned on it takes a few seconds to prepare in the\n"
                          "background (full precision meanwhile); after that it switches live.");
    if (hp && sc == 3)
    {
        const int hs = mgpu::gpu1::ui_scaler_half_state();
        if (hs == 4) { ImGui::SameLine(); ImGui::TextDisabled("(preparing...)"); }
        else if (hs == 1) { ImGui::SameLine(); ImGui::TextDisabled("(not available - full used)"); }
        else if (hs == 2) { ImGui::SameLine(); ImGui::TextDisabled("(card runs it at full)"); }
    }
    ImGui::EndDisabled();
    ImGui::TextDisabled(mgpu::gpu1::ui_scaler_active()
                            ? "Enlarging the game to the monitor."
                            : "For a game set below the monitor's resolution. Turning on/off: restart.");
}

// ---- UI6: COLLAPSIBLE SECTIONS ----
//
// The panel had grown into one long page in two columns. Each part is now a
// header that folds, with what it is set to on the right of the header, so a
// closed panel still reads as a summary. Which headers are open is kept in
// mgpu.ini (UiOpen, one bit per section) and comes back on the next launch.
enum ui_sec_id
{
    SEC_SCALE = 0, SEC_NEURAL, SEC_FG, SEC_WARP, SEC_LAT, SEC_HDR,
    SEC_VIEW, SEC_CAP, SEC_DLSS, SEC_HK, SEC_DIAG, SEC_COUNT
};
static const int UI_OPEN_DEFAULT = (1 << SEC_SCALE) | (1 << SEC_NEURAL) | (1 << SEC_FG);
static int  g_ui_open  = -1;     // bit per section; -1 = not read yet
static int  g_ui_force = -1;     // Expand all / Collapse all: 1 / 0 for one frame, -1 none
static bool g_ui_dirty = false;
static bool g_ui_scoped = false;  // a section's ID scope is open

// Each section's body gets its own ID scope. The panel used to be two child
// windows, which kept repeated labels ("off", "on", "auto") apart; in one
// window two "off" buttons would be the same button.
static void ui_scope_end()
{
    if (g_ui_scoped) { ImGui::PopID(); g_ui_scoped = false; }
}

static bool ui_section(int id, const char *title, const char *summary)
{
    ui_scope_end();
    mgpu::anim::section_end();   // PA1: the previous section's fade ends before this header
    if (g_ui_open < 0)
        g_ui_open = mgpu::gpu1::ui_ini_read("UiOpen", UI_OPEN_DEFAULT);
    const bool was = ((g_ui_open >> id) & 1) != 0;
    if (g_ui_force >= 0) ImGui::SetNextItemOpen(g_ui_force != 0, ImGuiCond_Always);
    else                 ImGui::SetNextItemOpen(was, ImGuiCond_Once);
    char lab[96];
    snprintf(lab, sizeof lab, "%s###mgpu_sec%d", title, id);
    const bool open = ImGui::CollapsingHeader(lab);
    mgpu::anim::section(g_anim_on, id, open, was);   // PA1: ripple on click; a newly opened body fades in
    if (summary != nullptr && summary[0] != '\0')
    {
        char cap[128];   // UI7: starts with a capital, like every label
        snprintf(cap, sizeof cap, "%s", summary);
        if (cap[0] >= 'a' && cap[0] <= 'z') cap[0] = (char)(cap[0] - 'a' + 'A');
        summary = cap;
        // Right-aligned on the header bar, in the disabled colour; left out when
        // the panel is too narrow for it to clear the title.
        const ImGuiStyle &s = ImGui::GetStyle();
        const ImVec2 mn = ImGui::GetItemRectMin();
        const ImVec2 mx = ImGui::GetItemRectMax();
        const float x = mx.x - ImGui::CalcTextSize(summary).x - s.FramePadding.x * 2.0f;
        const float title_end = mn.x + ImGui::GetFontSize() + s.FramePadding.x * 3.0f
                              + ImGui::CalcTextSize(title).x + s.ItemSpacing.x * 2.0f;
        if (x > title_end)
            ImGui::GetWindowDrawList()->AddText(ImVec2(x, mn.y + s.FramePadding.y),
                                                ImGui::GetColorU32(ImGuiCol_TextDisabled, 1.0f),
                                                summary, nullptr);
    }
    if (open != was) { g_ui_open ^= (1 << id); g_ui_dirty = true; }
    ImGui::PushID(1000 + id);
    g_ui_scoped = true;
    return open;
}

static void draw_mgpu_overlay_body(reshade::api::effect_runtime *)
{
    // UX1: with the panel in its own window, ReShade's docked tab only points there.
    if (mgpu::live_panel::own_window_shown() && !mgpu::live_panel::drawing_own())
    {
        ImGui::TextDisabled("The MGPU panel is open in its own window.");
        return;
    }
    // P7.10: THE UNSUPPORTED-API MESSAGE HAS TO LIVE HERE, and it is worth
    // saying why, because the obvious place was the bridge window's title and
    // that place cannot work. On a D3D11 or Vulkan title no D3D12 render device
    // is ever found, so no adapter is selected, so no device is created, so no
    // window exists to carry a title. This panel is registered on the GAME's
    // runtime as well, and ReShade's overlay draws on D3D11 and Vulkan - so it
    // is the one surface that still exists when the add-on has nothing to do.
    // A user who installs this on a D3D11 game and sees nothing at all has been
    // given no way to find out why, and will reasonably conclude it is broken.
    {
        mgpu::adapter::selection_result sel;
        mgpu::adapter::get_selection(sel);
        if (!sel.valid && mgpu::adapter::non_d3d12_swapchain_events() != 0)
        {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f),
                               "D3D11 and Vulkan are not supported. This add-on does nothing here.");
            ImGui::TextDisabled("It hooks ReShade's D3D12 path. Some Unity titles accept -force-d3d12.");
            return;
        }
    }

    // V19. Tell the bridge the panel is open, so AutoArm waits. Settings are
    // read at arm time, so a menu that gets armed out from under the reader is
    // a menu that does nothing.
    mgpu::gpu1::ui_panel_drawn();

    mgpu::gpu1::ui_state st;
    mgpu::gpu1::ui_read(st);

    // One status line, not three. It changes rather than accumulating.
    if (!st.armed)
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                           "Not armed - CTRL+ALT+F10 in gameplay. Settings below apply on arm.");
    else if (st.summarised)
        ImGui::TextUnformatted("Finished - ran to its bound. Restart the game to run another.");

    // UI6: every part of the panel folds; these open or close them all.
    if (ui_tip(ImGui::SmallButton("Expand All"), "Open every section.")) g_ui_force = 1;
    ImGui::SameLine();
    if (ui_tip(ImGui::SmallButton("Collapse All"), "Close every section.")) g_ui_force = 0;
    char sm[128];   // the summary shown on each header

    // DRV1 / GPU1: why the mod is not running, when it is the hardware or the
    // driver - above everything else, full width, so it cannot be missed.
    {
        char why[256];
        mgpu::gpu1::ui_driver_notice(why, sizeof why);
        if (why[0] != 0)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.35f, 0.25f, 1.0f));
            ImGui::TextWrapped("%s", why);
            ImGui::PopStyleColor();
            ImGui::TextDisabled("The game runs normally without the mod. Details in ReShade.log.");
            ImGui::Separator();
        }
    }

    {
        static const char *const sn[] = { "off", "bilinear", "FSR 1", "NIS" };
        const int s = mgpu::gpu1::ui_scaler();
        const int si = (s >= 0 && s <= 3) ? s : 0;
        if (si >= 2) snprintf(sm, sizeof sm, "%s, sharpness %d%%", sn[si], mgpu::gpu1::ui_scaler_sharp());
        else         snprintf(sm, sizeof sm, "%s", sn[si]);
    }
    if (ui_section(SEC_SCALE, "Scaling To The Monitor", sm))
        draw_scaler_controls();

    {
        static const char *const mn[] = { "default", "original (A)", "fast (B)" };
        const int m = mgpu::gpu1::ui_nr_model();
        const int si = (int)(st.style + 0.5f);
        if (!st.neural) snprintf(sm, sizeof sm, "off");
        else snprintf(sm, sizeof sm, "%s, Style %c, x%u", mn[(m >= 0 && m <= 2) ? m : 0],
                      (char)('A' + ((si >= 0 && si <= 2) ? si : 0)), st.passes);
    }
    if (ui_section(SEC_NEURAL, "Neural Rendering", sm))
    {
        bool neural = st.neural;
        if (ui_tip(ImGui::Checkbox("Neural stage", &neural), "Runs DLSS 5 neural rendering on the second GPU.\nOff shows the game's own frames instead."))
            mgpu::gpu1::ui_set_neural(neural);
        ImGui::SameLine();
        ImGui::TextDisabled(!neural ? "(off - the game's own frames are shown)" : st.nr_ok ? "(running)" : "(transport only)");

        // ---- Model tuning, first and always visible ----
        //
        // Moved to the top in P7.10. These are the controls the reference
        // implementation sets and this one leaves at the feature's defaults, so
        // they are the first thing to reach for when the image looks wrong - and
        // "the image looks wrong" is why most people will open this panel at all.
        // Burying them under four other groups meant nobody found them.
        ImGui::SeparatorText("Model");

        // NM1: which network the NR DLL runs (310.9.16+ carries two).
        {
            static int nm = -1;
            if (nm < 0) nm = mgpu::gpu1::ui_nr_model();
            ImGui::TextUnformatted("Network");
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("Default##nm", &nm, 0), "Leave the choice of network to the NR DLL. Applies on the next launch.")) mgpu::gpu1::ui_set_nr_model(0);
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("Original (A)##nm", &nm, 1), "NR's original network. Applies on the next launch.")) mgpu::gpu1::ui_set_nr_model(1);
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("Fast (B)##nm", &nm, 2), "The smaller network, about 2x faster than A. Applies on the next launch.")) mgpu::gpu1::ui_set_nr_model(2);
            ImGui::TextDisabled("Applies on the next launch.");
        }
        // UC1: NR's own HUD/text protection. Live.
        {
            int uc = mgpu::gpu1::ui_nr_uic();
            ImGui::TextUnformatted("UI correction");
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("Auto##uc", &uc, 0), "NR's own protection of on-screen text and HUD, left to the DLL.")) mgpu::gpu1::ui_set_nr_uic(0);
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("Off##uc", &uc, 1), "NR's protection of on-screen text and HUD turned off.")) mgpu::gpu1::ui_set_nr_uic(1);
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("On##uc", &uc, 2), "NR's protection of on-screen text and HUD always on.")) mgpu::gpu1::ui_set_nr_uic(2);
        }

        int style_i = (int)(st.style + 0.5f);
        ImGui::TextUnformatted("Style");
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("A", &style_i, 0), "Style A: the neural rendering style the feature uses by default.\nMoving any control in this group applies the whole group.")) mgpu::gpu1::ui_set_tuning_value(3, 0.0f);
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("B", &style_i, 1), "Style B: an alternative neural rendering style.")) mgpu::gpu1::ui_set_tuning_value(3, 1.0f);
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("C", &style_i, 2), "Style C: a second alternative neural rendering style.")) mgpu::gpu1::ui_set_tuning_value(3, 2.0f);

        float tone = st.tone_strength;
        if (ui_tip(ui_slider_float("Tone", &tone, 0.0f, 2.0f, "%.2f"), "Local tone strength: local contrast, which reads as ambient-occlusion-like\nshading. Lower it if colours look washed or flat. 1.00 = default."))
            mgpu::gpu1::ui_set_tuning_value(0, tone);
        float structure = st.structure_strength;
        if (ui_tip(ui_slider_float("Structure", &structure, 0.0f, 2.0f, "%.2f"), "Local structure strength: how strongly fine detail is rebuilt.\n1.00 = default."))
            mgpu::gpu1::ui_set_tuning_value(1, structure);
        float skin = st.skin_strength;
        if (ui_tip(ui_slider_float("Skin", &skin, 0.0f, 2.0f, "%.2f"), "Structure strength on skin. Lower keeps faces closer to the game's own.\n1.00 = default."))
            mgpu::gpu1::ui_set_tuning_value(2, skin);
        bool mask = st.auto_mask;
        if (ui_tip(ImGui::Checkbox("Auto mask", &mask), "NR's automatic mask (UseAutoMask in NVIDIA's DLSS-NR guide)."))
            mgpu::gpu1::ui_set_tuning_value(4, mask ? 1.0f : 0.0f);

        if (!st.tuning_on)
            ImGui::TextDisabled("Not applied yet - move any control above to enable the group.");
        else
        {
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "Applied - this is a tuning run.");
            ImGui::SameLine();
            if (ui_tip(ImGui::SmallButton("Reset"), "Stops applying the tuning group, so NR runs with its defaults.")) mgpu::gpu1::ui_set_tuning(false);
        }
        ImGui::TextDisabled("Washed or flat colour? Take tone down - 0.00 fixed it on the dev rig.");

        // ---- Passes ----
        ImGui::SeparatorText("Passes");
        int passes = (int)st.passes;
        for (unsigned i = 1; i <= st.max_passes; ++i)
        {
            char lab[8];
            snprintf(lab, sizeof lab, "x%u", i);
            if (i > 1) ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton(lab, &passes, (int)i), "How many neural rendering passes run on each frame. More passes give a\nstronger effect and cost more on the second GPU."))
                mgpu::gpu1::ui_set_passes(i);
        }
        // ONE line, and it goes red when the setting it warns about is active. The
        // panel used to carry six lines of explanation here; a warning nobody
        // finishes reading is not a warning. The reasoning is in mgpu.ini.
        if (passes >= 2 && mgpu::gpu1::ui_fov_mode() == 4)   // LR113
            ImGui::TextDisabled("x2 with Foveation: pass 2 runs on the foveated region only.");
        else if (passes >= 2)
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f),
                               "x2 is free to the game but holds the second GPU near its power "
                               "limit. x1 recommended.");
        else
            ImGui::TextDisabled("x1 leaves the second GPU about half idle.");
        // NM2: the 2nd pass's network - e.g. small then big, or small then small.
        if (st.max_passes >= 2)
        {
            static int nm2 = -1;
            if (nm2 < 0) nm2 = mgpu::gpu1::ui_nr_model2();
            ImGui::TextUnformatted("2nd pass network");
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("Default##nm2", &nm2, 0), "The 2nd pass runs the same network as the first (as before).")) mgpu::gpu1::ui_set_nr_model2(0);
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("Original (A)##nm2", &nm2, 1), "The big network on the 2nd pass: finishes the frame and can remove\nthe small network's shimmer on fine detail. Costs about twice B.")) mgpu::gpu1::ui_set_nr_model2(1);
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("Fast (B)##nm2", &nm2, 2), "The small network on the 2nd pass.")) mgpu::gpu1::ui_set_nr_model2(2);
            ImGui::TextDisabled("Used at x2. Applies on the next launch.");
        }

        // ---- LR113/LR114: Foveation - Off / Centre / Band ----
        // WHERE neural rendering happens. How sharp follows the global setting:
        // with Custom scale (DLSS On The Second GPU) every pass, the region's
        // too, runs at the Resolution scale; with it off, at native resolution.
        // Passes decides the rest: x1 = only the region is neural rendered (the
        // rest is the game's own picture); x2 = the whole picture gets pass 1
        // and the region also gets pass 2. Stored as FovNR=4 + FovShape; FovNR
        // 1-3 from an older mgpu.ini still run as they did.
        ImGui::SeparatorText("Foveation");
        {
            int fm = mgpu::gpu1::ui_fov_mode();
            {
                static const char *const fn[] = { "Off", "Centre", "Band" };
                int pick = fm == 0 ? 0 : fm == 2 ? 2 : fm == 4 ? (mgpu::gpu1::ui_fov_shape() ? 2 : 1) : 1;
                for (int i = 0; i < 3; ++i)
                {
                    if (i > 0) ImGui::SameLine();
                    char b[40];
                    snprintf(b, sizeof b, "%s##fv%d", fn[i], i);
                    if (ui_tip(ImGui::RadioButton(b, &pick, i),
                               "Neural rendering focused on the centre (or a band).\n"
                               "x1 passes: ONLY that region is neural rendered - the rest stays the\n"
                               "game's own picture, blended with a soft edge. Saves neural-card time.\n"
                               "x2 passes: the whole picture gets pass 1, the region also gets pass 2.\n"
                               "Sharpness follows Custom scale: on = the Resolution scale, off = native."))
                    {
                        if (i == 0) mgpu::gpu1::ui_set_fov_mode(0);
                        else { mgpu::gpu1::ui_set_fov_shape(i == 2 ? 1 : 0); mgpu::gpu1::ui_set_fov_mode(4); }
                        fm = mgpu::gpu1::ui_fov_mode();
                    }
                }
            }
            if (fm != 0)
            {
                const bool band_shape = fm == 2 || (fm == 4 && mgpu::gpu1::ui_fov_shape() == 1);
                const int fa = mgpu::gpu1::ui_fov_area();
                if (band_shape)
                {
                    ImGui::BeginDisabled(fa > 0);   // the screen-area slider decides instead
                    int fb = mgpu::gpu1::ui_fov_band();
                    if (ui_tip(ui_slider_int("Height##fv", &fb, 30, 90, "%d%%"), "Band height, as a share of the picture's height.")) mgpu::gpu1::ui_set_fov_band(fb);
                    ImGui::EndDisabled();
                    int bpv = mgpu::gpu1::ui_fov_bpos();
                    const char *bpf = bpv == 0 ? "top" : bpv == 50 ? "middle" : bpv == 100 ? "bottom" : "%d";
                    if (ui_tip(ui_slider_int("Position##fv", &bpv, 0, 100, bpf), "Band position: 0 top, 50 middle, 100 bottom.")) mgpu::gpu1::ui_set_fov_bpos(bpv);
                    bool fw = mgpu::gpu1::ui_fov_fullw();
                    if (ui_tip(ImGui::Checkbox("Full width on ultrawide##fv", &fw), "Lets the band run the full width on 21:9 and wider monitors (racing\ngames). Otherwise it stops at 16:9.")) mgpu::gpu1::ui_set_fov_fullw(fw);
                }
                else
                {
                    ImGui::BeginDisabled(fa > 0);
                    int fp = mgpu::gpu1::ui_fov_pct();
                    if (ui_tip(ui_slider_int("Size##fv", &fp, 30, 90, "%d%%"), "Centre box size, as a share of each side (60% of each side = 36% of the screen).")) mgpu::gpu1::ui_set_fov_pct(fp);
                    ImGui::EndDisabled();
                }
                int fav = fa;
                if (ui_tip(ui_slider_int("Screen area##fv", &fav, 0, 100, fav == 0 ? (band_shape ? "off (Height)" : "off (Size)") : "%d%% of screen"),
                           "How much of the whole screen the region covers.\n"
                           "60 = the box (or band) is 60% of the screen's area. A box keeps the\n"
                           "screen's shape; a band gets the height that makes the area.\n"
                           "0 = off: the Size / Height slider above decides.\n"
                           "On an ultrawide a centre box stops at 16:9 (use a full-width band).\n"
                           "Changing it restarts the region's NR history once."))
                    mgpu::gpu1::ui_set_fov_area(fav);
                const int cov = mgpu::gpu1::ui_fov_cov_x10();
                if (cov > 0) ImGui::TextDisabled("Covers %.1f%% of the screen (last frame).", (double)cov / 10.0);
                if (fm == 4)
                {
                    int fo = mgpu::gpu1::ui_fov_ofeather();
                    if (ui_tip(ui_slider_int("Soft edge##fvo", &fo, 0, 50, "%d%%"),
                               "Width of the blend at the region's edge. Wider hides NR's colour/light\nchange better where the region meets the rest of the picture."))
                        mgpu::gpu1::ui_set_fov_ofeather(fo);
                    const bool scaled = st.sr_on;   // Custom scale: SR is in the chain
                    if (st.passes <= 1u)
                        ImGui::TextDisabled(scaled ? "x1: only the region, at the Resolution scale; the rest is the game's own picture."
                                                   : "x1: only the region, at native resolution; the rest is the game's own picture.");
                    else
                        ImGui::TextDisabled(scaled ? "x2: pass 1 on the whole picture, pass 2 on the region - both at the Resolution scale."
                                                   : "x2: pass 1 on the whole picture, pass 2 on the region - both at native resolution.");
                    if (scaled && mgpu::gpu1::ui_rs_recon() != 1)
                        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "With Custom scale this needs Rebuild = Residual (Super Resolution > Advanced).");
                }
                else
                {
                    int ff = mgpu::gpu1::ui_fov_feather();
                    if (ui_tip(ui_slider_int("Soft edge##fv", &ff, 0, 50, "%d%%"), "Width of the blend at the box's edge.")) mgpu::gpu1::ui_set_fov_feather(ff);
                    ImGui::TextDisabled("Older setting from mgpu.ini (FovNR=%d: needs Custom scale and x1) - pick Centre or Band to switch.", fm);
                }
            }
        }

        // ---- Intensity ----
        ImGui::SeparatorText("Intensity");
        int pr = st.preset;
        if (ui_tip(ImGui::RadioButton("Manual", &pr, 0), "Set the strength of each pass yourself."))       mgpu::gpu1::ui_set_preset(0);
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("Front-loaded", &pr, 1), "Stronger early passes, lighter later ones.")) mgpu::gpu1::ui_set_preset(1);
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("Back-loaded", &pr, 2), "Lighter early passes, stronger later ones."))  mgpu::gpu1::ui_set_preset(2);

        float all = st.intensity[0];
        if (ui_tip(ui_slider_float("All passes", &all, 0.0f, 2.0f, "%.2f"), "The strength of every pass at once. 1.00 = NR's normal strength."))
            mgpu::gpu1::ui_set_intensity(0, all);
        // FV4: with foveation "centre 2x" the centre's second pass uses pass 2's
        // intensity, so its slider shows at x1 too.
        const bool fv4 = (mgpu::gpu1::ui_fov_mode() == 3);
        for (unsigned i = 0; i < st.max_passes && (i < st.passes || (fv4 && i == 1)); ++i)
        {
            char lab[32];
            snprintf(lab, sizeof lab, (i >= st.passes) ? "Pass 2 (centre 2x)" : "Pass %u", i + 1);
            float v = st.intensity[i];
            if (ui_tip(ui_slider_float(lab, &v, 0.0f, 2.0f, "%.2f"), "The strength of this pass alone."))
                mgpu::gpu1::ui_set_intensity(i + 1, v);
        }
        if (st.passes == 1)
            ImGui::TextDisabled("At x1 the three shapes are identical - there is one pass to shape.");

        // CS1: Color Strength. Live; written to mgpu.ini as ColorStrength.
        {
            float cs = mgpu::gpu1::ui_color_strength();
            if (ui_tip(ui_slider_float("Color strength", &cs, 0.0f, 1.0f, "%.2f"), "1.00 = the neural colours. Lower keeps NR's lighting but brings back the\ngame's own hue and saturation (skin, cloth, foliage)."))
                mgpu::gpu1::ui_set_color_strength(cs);
            ImGui::TextDisabled("1.00 = the neural colours. Lower keeps its lighting but restores");
            ImGui::TextDisabled("the game's own hue and saturation (skin, cloth, foliage).");
        }

        // NE1: neural rendering on 1 of every N frames. Live; written to mgpu.ini.
        ImGui::SeparatorText("Neural Render Rate");
        {
            int ne = mgpu::nrreuse::interval();
            bool ch = false;
            ch |= ui_tip(ImGui::RadioButton("Every frame##ne", &ne, 1), "Every real frame is neural-rendered (the default).");
            ImGui::SameLine();
            ch |= ui_tip(ImGui::RadioButton("1 in 2##ne", &ne, 2), "Neural rendering on every other real frame. The frames between show the\nlast neural frame moved into place with the game's motion vectors.\nAbout half the neural card's NR work, so the game can run faster.");
            ImGui::SameLine();
            ch |= ui_tip(ImGui::RadioButton("1 in 3##ne", &ne, 3), "Neural rendering on 1 of every 3 real frames. Saves more, but each neural\nframe is reused longer: more edge artifacts in fast motion.");
            if (ch) { mgpu::nrreuse::set_interval(ne); (void)mgpu::gpu1::ui_ini_write("NrInterval", ne); }
            if (ne > 1)
            {
                // LR109 NE2: on by default; off only to compare.
                bool hold = mgpu::nrreuse::hold();
                if (ui_tip(ImGui::Checkbox("Even timing##ne2", &hold),
                           "Holds each reused frame until it is as late after capture as a neural frame,\n"
                           "so real frames reach the screen evenly. The neural card's work is unchanged.\n"
                           "Off: reused frames are shown as soon as they are ready - every other frame\n"
                           "early, which can judder. On is recommended; [MGPU][NE2] in the log shows the hold."))
                {
                    mgpu::nrreuse::set_hold(hold);
                    (void)mgpu::gpu1::ui_ini_write("NrPaceHold", hold ? 1 : 0);
                }
                const mgpu::nrreuse::stats ns = mgpu::nrreuse::snapshot();
                if (ns.failed)
                    ImGui::TextDisabled("Turned itself off for this run - see [MGPU][NE1] in the log.");
                else if (!ns.active || ns.neural + ns.reused == 0)
                    ImGui::TextDisabled("Waiting for the stream (starts with the next neural frame).");
                else
                {
                    ImGui::TextDisabled("Reused %.0f%% of frames   warp GPU %.3f ms   cuts %u", (double)ns.reused_pct,
                                        (double)ns.gpu_ms, ns.cuts);
                    ImGui::TextDisabled("Filled from the game frame: off-screen %.1f%%  uncovered %.1f%%",
                                        (double)ns.rej_off, (double)ns.rej_depth);
                    ImGui::TextDisabled("Numbers refresh every 10 s. Needs the game's motion vectors.");
                }
            }
        }

        // TC1: temporal stabilisation. Live; written to mgpu.ini.
        ImGui::SeparatorText("Temporal Stabilization");
        {
            int tm = mgpu::tstab::mode();
            bool ch = false;
            ch |= ui_tip(ImGui::RadioButton("Off##tc", &tm, 0), "No history, no GPU work.");
            ImGui::SameLine();
            ch |= ui_tip(ImGui::RadioButton("Observe##tc", &tm, 1), "Builds the history and measures the shimmer - the picture is NOT changed.\nUse it to get a baseline before turning stabilization on.");
            ImGui::SameLine();
            ch |= ui_tip(ImGui::RadioButton("Stabilize##tc", &tm, 2), "Blends each real NR frame with its own motion-compensated history.\nRuns before frame generation, once per real frame.");
            if (ch) { mgpu::tstab::set_mode(tm); (void)mgpu::gpu1::ui_ini_write("TemporalStab", tm); }
            if (tm != 0)
            {
                int ts = mgpu::tstab::strength();
                if (ui_tip(ui_slider_int("Strength##tc", &ts, 0, 100, "%d%%"), "The most history any pixel gets (100% = 90%). DLSS-NR is already\ntemporal: keep this low; high values smear moving detail."))
                {
                    mgpu::tstab::set_strength(ts);
                    (void)mgpu::gpu1::ui_ini_write("TemporalStabStrength", ts);
                }
                bool dbg = mgpu::tstab::debug() != 0;
                if (ui_tip(ImGui::Checkbox("Show rejected history##tc", &dbg), "Red: reprojected off-screen. Green: depth mismatch (disocclusion).\nBlue: colour outside the neighbourhood. Grey: history weight."))
                {
                    mgpu::tstab::set_debug(dbg ? 1 : 0);
                    (void)mgpu::gpu1::ui_ini_write("TemporalStabDebug", dbg ? 1 : 0);
                }
                const mgpu::tstab::stats ts2 = mgpu::tstab::snapshot();
                if (ts2.failed)
                    ImGui::TextDisabled("Turned itself off for this run - see [MGPU][TC1] in the log.");
                else if (!ts2.active || ts2.frames == 0)
                    ImGui::TextDisabled("Waiting for the stream (starts with the next real frame).");
                else
                {
                    ImGui::TextDisabled("GPU %.3f ms   shimmer %.2f   changed %.2f   history %.0f%%",
                                        (double)ts2.gpu_ms, (double)ts2.shimmer, (double)ts2.changed, (double)ts2.weight);
                    ImGui::TextDisabled("Rejected: off-screen %.1f%%  depth %.1f%%  colour %.1f%%   resets %u, cuts %u",
                                        (double)ts2.rej_off, (double)ts2.rej_depth, (double)ts2.rej_color, ts2.resets, ts2.cuts);
                    ImGui::TextDisabled("Numbers refresh every 10 s. Lower shimmer = steadier picture.");
                }
            }
        }
    }

    {
        const int fgm = mgpu::gpu1::ui_frame_gen();
        const char *e = (fgm == 0) ? "off" : (fgm == 2) ? "motion view" : (fgm == 3) ? "AMD FSR 3"
                      : (fgm == 4) ? "NVIDIA DLSS FG" : "BUILT-IN";
        char mul[16] = "", cap[24] = "";
        if (fgm == 4) snprintf(mul, sizeof mul, ", %dx", mgpu::gpu1::ui_fg_mult());
        if (mgpu::gpu1::ui_tf_cap_on()) snprintf(cap, sizeof cap, ", cap %d", mgpu::gpu1::ui_tf_cap());
        snprintf(sm, sizeof sm, "%s%s%s", e, mul, cap);
    }
    if (ui_section(SEC_FG, "Frame Generation", sm))
    // ---- FG1: frame generation, its own section so it is easy to find ----
    {
        // RC1: the game changed resolution after the stream started - frame
        // generation has no motion vectors until a restart, so the section is
        // greyed out under one line saying so (nowhere else on screen).
        // LR1 (LR97): only for a change the bridge could NOT follow (most DLSS
        // quality and model changes are followed live and never show this),
        // and a format-only change is named as one.
        const bool rc_lock = mgpu::gpu1::ui_res_changed();
        if (rc_lock)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.75f, 0.2f, 1.0f));
            ImGui::TextWrapped("%s", mgpu::gpu1::ui_res_change_kind() == 2
                                         ? "MOTION VECTOR FORMAT CHANGE DETECTED - PLEASE RESTART GAME FOR FG"
                                         : "RESOLUTION CHANGE DETECTED - PLEASE RESTART GAME FOR FG");
            ImGui::PopStyleColor();
            ImGui::BeginDisabled();
        }
        const int fgm = mgpu::gpu1::ui_frame_gen();
        bool fg_on = (fgm != 0);
        if (ui_tip(ImGui::Checkbox("Frame generation", &fg_on), tipf("Makes in-between frames on the second GPU from the game's motion vectors\nand depth, so the render card does no extra work. Also %s.", hkn(mgpu::hotkeys::A_FRAMEGEN))))
            mgpu::gpu1::ui_set_frame_gen(fg_on ? mgpu::gpu1::ui_frame_gen_last() : 0);
        ImGui::SameLine();
        ImGui::TextDisabled("(live - also %s in game)", hkn(mgpu::hotkeys::A_FRAMEGEN));
        // TF3: the Limiter caps the game on its own, with any generator and
        // any multiplier - or with frame generation off.
        {
            bool cap_on = mgpu::gpu1::ui_tf_cap_on();
            if (ui_tip(ImGui::Checkbox("Limiter##tf", &cap_on), "Caps the game's frame rate, with any generator and multiplier, or with\nframe generation off. Turn the game's own cap off.")) mgpu::gpu1::ui_set_tf_cap_on(cap_on);
            ImGui::SameLine();
            ImGui::BeginDisabled(!cap_on);
            int cap = mgpu::gpu1::ui_tf_cap();
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9.0f);
            if (ui_tip(ui_slider_int("##tfcap", &cap, 20, 240, "%d fps"), "The game's frame-rate cap.")) mgpu::gpu1::ui_set_tf_cap(cap);
            ImGui::EndDisabled();
            if (cap_on)
            {
                ImGui::SameLine();
                ImGui::TextDisabled("(turn the game's own cap off)");
            }
        }
        ImGui::BeginDisabled(!fg_on);
        // FSR1: which generator.
        int eng = (fgm == 3) ? 1 : (fgm == 4) ? 2 : 0;
        ImGui::TextUnformatted("Generator");
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("BUILT-IN##fge", &eng, 0), "The mod's own generator: one in-between frame per real frame, made from\nthe game's motion vectors.") && (fgm == 3 || fgm == 4)) mgpu::gpu1::ui_set_frame_gen(1);
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("AMD FSR 3##fge", &eng, 1), "AMD FSR 3 frame generation. Needs\namd_fidelityfx_framegeneration_dx12.dll in the mgpu folder.") && fgm != 3) mgpu::gpu1::ui_set_frame_gen(3);
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("NVIDIA DLSS FG##fge", &eng, 2), "NVIDIA DLSS Frame Generation on the second GPU (RTX 40/50), 2x to 6x as\nits driver allows. Uses the driver's own model.") && fgm != 4) mgpu::gpu1::ui_set_frame_gen(4);   // DLSSG1
        if (fgm == 4)
        {
            const int ds = mgpu::gpu1::ui_dlssg_state();
            if (ds < 0)
                ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f),
                                   "NVIDIA frame generation failed to start - using BUILT-IN (see ReShade.log [MGPU][DLSSG1]).");
            else if (ds > 0)
                ImGui::TextDisabled("NVIDIA DLSS frame generation running.");
            else
                ImGui::TextDisabled("NVIDIA DLSS frame generation starts on the next frame.");
            // DLSSG2/MFG6: Multi Frame Generation, 2x-6x. The neural card's
            // driver says how far it goes (DLSSG.MultiFrameCountMax): RTX 40 =
            // 2x only, RTX 50 = 4x, 6x with newer drivers. Until NVIDIA FG has
            // started that is unknown, so every choice is offered; anything
            // above the card's limit then runs at the limit (shown below).
            // TF1: target frame rate - the game cap plus an automatic multiplier.
            bool tf = mgpu::gpu1::ui_tf_on();
            const bool dyn_m = mgpu::gpu1::ui_fg_dyn_on();   // DMF1
            ImGui::BeginDisabled(dyn_m);
            if (ImGui::Checkbox("Target frame rate (multiplier picked automatically)##tf", &tf))
                mgpu::gpu1::ui_set_tf_on(tf);
            ImGui::EndDisabled();
            if (dyn_m && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("Off while the dynamic multiplier is on.");
            if (tf)
            {
                // The monitor's refresh, for the "paces evenly" hint.
                static int s_hz = 0;
                static unsigned long long s_hz_t = 0;
                if (GetTickCount64() - s_hz_t > 2000ull)
                {
                    s_hz_t = GetTickCount64();
                    HWND gw = (HWND)mgpu::gpu1::dcomp_game_hwnd();
                    HMONITOR mon = MonitorFromWindow(gw != nullptr ? gw : GetForegroundWindow(), MONITOR_DEFAULTTOPRIMARY);
                    MONITORINFOEXW mi{}; mi.cbSize = sizeof mi;
                    DEVMODEW dm{}; dm.dmSize = sizeof dm;
                    if (GetMonitorInfoW(mon, &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm))
                        s_hz = (int)dm.dmDisplayFrequency;
                }
                const float w = ImGui::GetFontSize() * 12.0f;
                int tgt = mgpu::gpu1::ui_tf_target();
                ImGui::SetNextItemWidth(w);
                if (ui_tip(ui_slider_int("Target##tf", &tgt, 30, s_hz > 30 ? (s_hz > 480 ? 480 : s_hz) : 480, "%d fps"), "The frame rate to show. The multiplier is picked from the game's measured\nframe rate and re-picked when it changes."))
                    mgpu::gpu1::ui_set_tf_target(tgt);
                if (!mgpu::gpu1::ui_tf_cap_on())
                    ImGui::TextDisabled("Limiter off: the multiplier follows the game's own frame rate.");
                const float rf = mgpu::gpu1::ui_tf_real_fps();
                const int maxm_tf = mgpu::gpu1::ui_dlssg_max_mult();
                const int pk = mgpu::gpu1::ui_tf_pick();
                // TF4: the overload brake.
                bool brk = mgpu::gpu1::ui_tf_brake_on();
                if (ui_tip(ImGui::Checkbox("Overload brake (step down when the neural card can't keep up)##tf", &brk), "If the frames shown fall more than 8% short for 2 s, the multiplier steps\ndown one notch, holds 30 s, then tries again."))
                    mgpu::gpu1::ui_set_tf_brake_on(brk);
                if (rf > 0.0f && pk != 0)
                {
                    const float shown = mgpu::gpu1::ui_tf_out_fps();
                    if (shown > 0.0f)
                        ImGui::TextDisabled("Now: game %.1f fps x %d - shown %.0f fps (expected %.0f).", rf, pk, shown,
                                            mgpu::gpu1::ui_tf_expected_fps());
                    else
                        ImGui::TextDisabled("Now: game %.1f fps x %d = ~%.0f fps.", rf, pk, rf * (float)pk);
                    const int ceil_m = mgpu::gpu1::ui_tf_ceiling();
                    if (brk && ceil_m >= 2)
                        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.30f, 1.0f),
                                           "Neural card at its limit - held at %dx (retry in %d s).", ceil_m,
                                           mgpu::gpu1::ui_tf_retry_s());
                    else if (mgpu::gpu1::ui_tf_short())
                        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.30f, 1.0f),
                                           "The neural card can't keep up at %dx%s.", pk,
                                           brk ? "" : " (brake off)");
                    // Out of reach: already at the card's highest multiplier and
                    // still clearly short of the target.
                    const int mx = (maxm_tf >= 2) ? maxm_tf : 6;
                    if (pk >= mx && rf * (float)pk < (float)tgt * 0.95f)
                        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.30f, 1.0f),
                                           "Target out of reach: %dx is this card's limit.", mx);
                }
                else
                    ImGui::TextDisabled("Picks the multiplier once the game is running.");
                if (s_hz > 0 && (s_hz % tgt) != 0)
                    ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.30f, 1.0f),
                                       "%d fps does not divide %d Hz evenly - uneven without G-SYNC.", tgt, s_hz);
            }
            // AT1: auto-tune - tries Limiter x multiplier pairs and keeps the best.
            {
                const int ast = mgpu::gpu1::ui_at_state();
                if (ast == 1 || ast == 2)
                {
                    if (ui_tip(ImGui::Button("Cancel auto-tune##at"), "Stops auto-tune and changes nothing.")) mgpu::gpu1::ui_at_cancel();
                    ImGui::SameLine();
                    int c = 0, m = 0, n = 0, t = 0;
                    mgpu::gpu1::ui_at_progress(&c, &m, &n, &t);
                    if (ast == 1) ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.30f, 1.0f), "Close this panel and play - tuning starts then.");
                    else ImGui::TextDisabled("Testing %d fps x %d (test %d, target %d fps).", c, m, n + 1, t);
                }
                else
                {
                    ImGui::BeginDisabled(dyn_m);   // DMF1: nothing fixed to tune
                    const bool at_click = ui_tip(ImGui::Button("Auto-tune##at"), "Click, close the panel and play for a minute or two. It tries Limiter x\nmultiplier pairs and keeps the highest smooth output with the fewest\ngenerated frames.");
                    ImGui::EndDisabled();
                    if (at_click)
                    {
                        int hz = 0;
                        HWND gw = (HWND)mgpu::gpu1::dcomp_game_hwnd();
                        HMONITOR mon = MonitorFromWindow(gw != nullptr ? gw : GetForegroundWindow(), MONITOR_DEFAULTTOPRIMARY);
                        MONITORINFOEXW mi{}; mi.cbSize = sizeof mi;
                        DEVMODEW dm{}; dm.dmSize = sizeof dm;
                        if (GetMonitorInfoW(mon, &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm))
                            hz = (int)dm.dmDisplayFrequency;
                        mgpu::gpu1::ui_at_start(hz);
                    }
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Tries Limiter x multiplier pairs while you play (about 1-2 minutes)\n"
                                          "and keeps the highest smooth output with the fewest generated frames.\n"
                                          "Close the panel after clicking. Progress shows top-right.");
                    ImGui::SameLine();
                    int c = 0, m = 0; float o = 0.0f;
                    mgpu::gpu1::ui_at_result(&c, &m, &o);
                    if (ast == 3) ImGui::TextDisabled("Best: Limiter %d x %d = %.0f fps (applied).", c, m, o);
                    else if (ast == 4) ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.30f, 1.0f), "Auto-tune stopped without a result - the log says why ([MGPU][AT1]).");
                    else if (ast == 5) ImGui::TextDisabled("Cancelled - nothing changed.");
                    else ImGui::TextDisabled("Finds the best Limiter and multiplier for you.");
                }
            }
            int mult = mgpu::gpu1::ui_fg_mult();
            const int maxm = mgpu::gpu1::ui_dlssg_max_mult();
            const int run  = mgpu::gpu1::ui_fg_mult_running();
            // DMF1: dynamic multiplier - a count per real frame toward a target.
            {
                bool dyn = dyn_m;
                ImGui::BeginDisabled(tf);
                if (ImGui::Checkbox("Dynamic multiplier##dmf", &dyn)) mgpu::gpu1::ui_set_fg_dyn_on(dyn);
                ImGui::EndDisabled();
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                    ImGui::SetTooltip("%s", tf ? "Off while target frame rate is on."
                        : "Each real frame gets as many in-between frames as it takes to reach\n"
                          "the target, so the game needs no cap (like DLSS 4.5 Dynamic MFG).\n"
                          "Spacing changes slightly between frames; a fixed cap x multiplier\n"
                          "is the steadier choice.");
                if (dyn)
                {
                    int tg = mgpu::gpu1::ui_fg_dyn_target();
                    if (ui_tip(ui_slider_int("Shown fps##dmf", &tg, 60, 360, "%d fps"), "The frame rate the dynamic multiplier aims to show.")) mgpu::gpu1::ui_set_fg_dyn_target(tg);
                    // FC1: frame spacing - the original per-pair spacing (default) or the
                    // even frame clock (FGClock=1). Live; either can be picked at any time.
                    int fc = mgpu::gpu1::ui_fg_clock() ? 1 : 0;
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted("Frame spacing");
                    ImGui::SameLine();
                    if (ui_tip(ImGui::RadioButton("Per real frame##fc", &fc, 0),
                               "The original method: the frames made from each real frame are spaced\n"
                               "evenly inside it. Spacing changes a little from one real frame to the\n"
                               "next. The lowest delay."))
                        mgpu::gpu1::ui_set_fg_clock(false);
                    ImGui::SameLine();
                    if (ui_tip(ImGui::RadioButton("Even clock##fc", &fc, 1),
                               "Every frame on one steady clock at the shown fps. For each tick the\n"
                               "in-between frame nearest in time is shown; a late frame is skipped,\n"
                               "never rushed. Steadier frame times, about one tick (4-7 ms) more delay.\n"
                               "Compare the [MGPU][FC1] lines in ReShade.log with each setting."))
                        mgpu::gpu1::ui_set_fg_clock(true);
                }
            }
            ImGui::BeginDisabled(tf || dyn_m);   // TF1 / DMF1 pick it
            ImGui::TextUnformatted("Multiplier");
            static const char *const kMultLabel[5] = { "2x##fgm", "3x##fgm", "4x##fgm", "5x##fgm", "6x##fgm" };
            for (int m = 2; m <= 6; ++m)
            {
                ImGui::SameLine();
                const bool over = (maxm != 0 && m > maxm);
                ImGui::BeginDisabled(over);
                if (ImGui::RadioButton(kMultLabel[m - 2], &mult, m)) mgpu::gpu1::ui_set_fg_mult(m);
                ImGui::EndDisabled();
                if (over && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                    ImGui::SetTooltip("This card's driver allows up to %dx.", maxm);
            }
            ImGui::EndDisabled();   // TF1
            // TF4: with the multiplier picked by hand, the brake does not touch
            // it - but say when the card can't deliver it.
            if (!tf && !dyn_m && run != 0 && mgpu::gpu1::ui_tf_short())
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.30f, 1.0f),
                                   "%dx gives ~%.0f of %.0f fps - the neural card can't keep up.", run,
                                   mgpu::gpu1::ui_tf_out_fps(), mgpu::gpu1::ui_tf_expected_fps());
            // MFG7: a change takes a moment to reach the running frame
            // generation; until then the running value lags the choice. Only
            // name a reason once the choice has stood for 2 s.
            static int s_mult_seen = 0;
            static unsigned long long s_mult_t = 0;
            const unsigned long long now_ms = GetTickCount64();
            if (mult != s_mult_seen) { s_mult_seen = mult; s_mult_t = now_ms; }
            const bool settling = now_ms - s_mult_t < 2000ull;
            if (dyn_m)   // DMF1: the running average in place of the fixed multiplier's status
            {
                const float avg = mgpu::gpu1::ui_fg_dyn_avg();
                if (avg <= 0.0f) ImGui::TextDisabled("Dynamic multiplier starts with the next frames.");
                else if (maxm > 0) ImGui::TextDisabled("Running at %.2fx on average (this card allows up to %dx).", avg, maxm);
                else ImGui::TextDisabled("Running at %.2fx on average.", avg);
            }
            else if (maxm == 0)
                ImGui::TextDisabled("The card's limit is read when NVIDIA frame generation starts.");
            else if (run != 0 && run < mult && mult > maxm)
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.30f, 1.0f),
                                   "Running at %dx: the card's driver allows no more.", run);
            else if (run != 0 && run < mult && !settling && mgpu::gpu1::ui_fg_extras_failed())
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.30f, 1.0f),
                                   "Running at %dx: no video memory for more (see ReShade.log [MGPU][MFG6]).", run);
            else if (run != 0 && run != mult && settling)
                ImGui::TextDisabled("Switching to %dx...", mult);
            else if (run != 0)
                ImGui::TextDisabled("Running at %dx (this card allows up to %dx).", run, maxm);
            ImGui::TextDisabled("Keep NR fps x multiplier at or under the monitor's refresh rate.");
        }
        if (fgm == 3)
        {
            const int fs = mgpu::gpu1::ui_fsr_state();
            if (fs < 0)
                ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f),
                                   "AMD FSR failed to start - using BUILT-IN (see ReShade.log [MGPU][FSR]).");
            else if (fs > 0)
            {
                char iu[160];   // DV2: which DLL, and its frame generation version
                mgpu::gpu1::ui_fsr_in_use(iu, sizeof iu);
                ImGui::TextDisabled("%s", iu[0] ? iu : "AMD FSR 3 running.");
            }
            else
                ImGui::TextDisabled("AMD FSR 3 starts on the next frame (needs the AMD DLL in the mgpu folder).");
            // SF2/X3: 3x and 4x need the rebuilt AMD DLL; without it, 2x - or, for
            // 4x only, the old chain (AC1) if allowed, marked not optimal.
            const bool reb = mgpu::gpu1::ui_fsr_rebuilt();
            const bool fb = mgpu::gpu1::ui_fsr_chain_fallback();
            int am = mgpu::gpu1::ui_fsr_mult();
            if ((am == 3 && !reb) || (am == 4 && !reb && !fb)) am = 2;   // what actually runs
            ImGui::TextUnformatted("Frames");
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("2x##am", &am, 2), "One in-between frame per pair of real frames (AMD's own DLL).")) mgpu::gpu1::ui_set_fsr_mult(2);
            ImGui::SameLine();
            ImGui::BeginDisabled(!reb);
            if (ui_tip(ImGui::RadioButton("3x##am", &am, 3), "Two in-between frames, at 1/3 and 2/3, from one optical flow (rebuilt DLL).\n"
                                                             "Best when the game holds 50+ fps: quicker response, smaller gaps to fill."))
                mgpu::gpu1::ui_set_fsr_mult(3);
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(!reb && !fb);
            if (ui_tip(ImGui::RadioButton(reb ? "4x##am" : "4x (Chained - not optimal)##am", &am, 4),
                       reb ? "Three in-between frames, at 1/4, 1/2 and 3/4, from one optical flow (rebuilt DLL)."
                           : "Two AMD instances: the 1/4 and 3/4 frames are made from the 1/2 frame.\n"
                             "Heavier, and fast motion may smear more than 2x."))
                mgpu::gpu1::ui_set_fsr_mult(4);
            ImGui::EndDisabled();
            // GV1: the rebuilt DLL's quality preset (3x/4x). Live.
            if (reb)
            {
                const int qs = mgpu::gpu1::ui_fsr_quality_support();
                int aq = mgpu::gpu1::ui_fsr_quality();
                ImGui::TextUnformatted("Quality");
                ImGui::SameLine();
                ImGui::BeginDisabled(qs == 0);
                if (ui_tip(ImGui::RadioButton("Quality##aq", &aq, 0), "AMD's full gap filling (as before).")) mgpu::gpu1::ui_set_fsr_quality(0);
                ImGui::SameLine();
                if (ui_tip(ImGui::RadioButton("Balanced##aq", &aq, 1), "Lighter gap filling behind moving things (2-pixel steps, at most 64).\n"
                                                                       "Cheaper, fewer spikes on fast pans; 3x/4x only.")) mgpu::gpu1::ui_set_fsr_quality(1);
                ImGui::SameLine();
                if (ui_tip(ImGui::RadioButton("Fast##aq", &aq, 2), "Lightest gap filling (3-pixel steps, at most 24). Most likely to show\n"
                                                                   "edge artifacts on fast pans; 3x/4x only.")) mgpu::gpu1::ui_set_fsr_quality(2);
                ImGui::EndDisabled();
                if (qs == 0)
                {
                    ImGui::SameLine();
                    ImGui::TextDisabled("needs the GV1 rebuilt DLL");
                }
            }
            if (!reb)
            {
                ImGui::SameLine();
                ImGui::TextDisabled("Rebuilt AMD DLL not found");
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Put amd_fidelityfx_framegeneration_mgpu1_dx12.dll in the mgpu folder\n"
                                      "(next to AMD's DLL) for 3x and full-quality 4x. Running 2x.");
                bool fbv = fb;
                if (ui_tip(ImGui::Checkbox("Allow chained 4x without it##acfb", &fbv),
                           "Uses the older two-instance 4x instead (not optimal)."))
                    mgpu::gpu1::ui_set_fsr_chain_fallback(fbv);
            }
        }
        bool hf = mgpu::gpu1::ui_fg_hudfix();
        if (ui_tip(ImGui::Checkbox("HUD fix (keep on-screen text and menus still)", &hf), "Keeps on-screen text, markers and menus still in generated frames."))
            mgpu::gpu1::ui_set_fg_hudfix(hf);
        // HUD1: the HUD-less frame search (HudProbe=1 in mgpu.ini).
        if (mgpu::hudprobe::enabled())
        {
            const int hs = mgpu::hudprobe::state();
            ImGui::BeginDisabled(hs != 0);
            if (ui_tip(ImGui::Button(tipf("Capture HUD-less candidates (%s)###hlcap", hkn(mgpu::hotkeys::A_HUDPROBE))), "Saves candidate scene images without the HUD to mgpu\\hudprobe, for\nfinding the HUD-less picture in a new game."))
                mgpu::hudprobe::request_capture();
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (hs != 0)
                ImGui::TextDisabled("working...");
            else if (mgpu::hudprobe::last_capture_id() != 0)
                ImGui::TextDisabled("capture %u: %u images in mgpu\\hudprobe",
                                    mgpu::hudprobe::last_capture_id(),
                                    mgpu::hudprobe::last_capture_images());
        }
        // UI6: the less-used choices, folded.
#ifndef MGPU_PRODUCTION
        if (ui_tip(ImGui::TreeNode("More Frame Generation Options##fgmore"), "FG Lite, the frame generation DLL and motion view."))
#else
        if (ui_tip(ImGui::TreeNode("More Frame Generation Options##fgmore"), "FG Lite and the frame generation DLL."))   // MV1
#endif
        {
            // FL1
            static int fgl = -1, fgs = -1;
            if (fgl < 0) { fgl = mgpu::gpu1::ui_fg_lite(); fgs = mgpu::gpu1::ui_fg_source(); }
            ImGui::BeginDisabled(fgm != 4);
            bool lite = fgl != 0;
            if (ui_tip(ImGui::Checkbox("FG Lite (faster, slightly softer)", &lite), "Asks NVIDIA frame generation for its lighter blending mode: faster,\nslightly softer. Needs a 310.9.16+ DLL. Applies on the next launch.")) { fgl = lite ? 1 : 0; mgpu::gpu1::ui_set_fg_lite(fgl); }
            bool own = fgs != 0;
            if (ui_tip(ImGui::Checkbox("Use mgpu\\nvngx_dlssg.dll", &own), "Loads mgpu\\nvngx_dlssg.dll ahead of the driver's copy, so a newer DLL can\nbe used. Applies on the next launch.")) { fgs = own ? 1 : 0; mgpu::gpu1::ui_set_fg_source(fgs); }
            ImGui::EndDisabled();
            ImGui::TextDisabled(fgm == 4 ? "Both apply on the next launch." : "These two are for NVIDIA DLSS FG.");
#ifndef MGPU_PRODUCTION   // MV1: a diagnostic tool - not in the release build
            bool mv = (fgm == 2);
            ImGui::BeginDisabled(fgm == 3 || fgm == 4);
            if (ui_tip(ImGui::Checkbox("Motion view (debug: shows the motion vectors instead)", &mv), "Debug: shows the motion vectors instead of the picture (BUILT-IN only)."))
                mgpu::gpu1::ui_set_frame_gen(mv ? 2 : 1);
            ImGui::EndDisabled();
#endif
            ImGui::TreePop();
        }
        ImGui::EndDisabled();
        if (fg_on)
            ImGui::Text("generated: %.1f fps", mgpu::gpu1::hud_gen_fps());
        // UI2: this line described the mod's own generator only; with NVIDIA
        // frame generation (3x-6x, dynamic) it was wrong. The NVIDIA status is
        // shown under the multiplier row.
        if (fgm != 4)
            ImGui::TextDisabled("One in-between frame per NR frame from the game's motion vectors. "
                                "Adds about half a frame of latency.");
        if (rc_lock) ImGui::EndDisabled();
    }

    // ---- FW1: Frame Warp. Live; every control writes mgpu.ini.
    if (ui_section(SEC_WARP, "Frame Warp", mgpu::framewarp::enabled() ? "on" : "off"))
    {
        bool fw = mgpu::framewarp::enabled();
        if (ui_tip(ImGui::Checkbox("Frame Warp - camera turns show up at once##fw", &fw), "Shifts each shown frame by the newest mouse movement, so camera turns\nshow up at once instead of a frame later. Pauses in menus."))
            mgpu::framewarp::set_enabled(fw);
        ImGui::BeginDisabled(!fw);
        static int fws = -1;
        if (fws < 0 || !ImGui::IsAnyItemActive()) fws = mgpu::framewarp::scale();
        float fwsf = (float)fws / 1000.0f;
        if (ui_tip(ui_slider_float("Degrees per mouse count##fw", &fwsf, 0.001f, 0.500f, "%.3f",
                               ImGuiSliderFlags_Logarithmic), "How far the camera turns per mouse count, in degrees.\nAuto-calibrate learns it."))
        {
            fws = (int)(fwsf * 1000.0f + 0.5f);
            if (fws < 1) fws = 1;
            mgpu::framewarp::set_scale(fws);
        }
        static int fwp = -1;
        if (fwp < 0 || !ImGui::IsAnyItemActive()) fwp = mgpu::framewarp::strength();
        if (ui_slider_int("Strength (%)##fw", &fwp, 0, 100))
            mgpu::framewarp::set_strength(fwp);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("How much of the delay to make up. Higher = snappier turns, more edge stretch.");
        bool fwi = mgpu::framewarp::invert_y();
        if (ui_tip(ImGui::Checkbox("Game uses inverted vertical look##fw", &fwi), "Tick if the game is set to inverted vertical look."))
            mgpu::framewarp::set_invert_y(fwi);
        static int fwl = -1;
        if (fwl < 0 || !ImGui::IsAnyItemActive()) fwl = mgpu::framewarp::lead_ms();
        if (ui_tip(ui_slider_int("Extra lead (ms)##fw", &fwl, 0, 60), "Shifts a little further ahead than the measured delay."))
            mgpu::framewarp::set_lead_ms(fwl);
        char fwst[200];
        mgpu::framewarp::status(fwst, sizeof fwst);
        ImGui::TextDisabled("status: %s", fwst);
        // FW2/FW3: calibration stays usable with Frame Warp off, so it can be
        // set up before turning the warp on.
        ImGui::EndDisabled();
        // FW2: field of view in use, and the one-click calibration.
        const char *fsrc = "";
        const float fov = mgpu::framewarp::fov_in_use((float)mgpu::gpu1::ui_ini_read("FSRFov", 90), &fsrc);
        ImGui::TextDisabled("field of view %.1f deg (%s)", fov, fsrc);
        bool fwa = mgpu::framewarp::auto_calibrate();
        if (ImGui::Checkbox("Auto-calibrate##fw", &fwa))
            mgpu::framewarp::set_auto_calibrate(fwa);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Learns the settings from your camera turns while Frame Warp is on.");
        const bool cal = mgpu::framewarp::calibrating();
        if (!cal)
        {
            if (ui_tip(ImGui::Button("Calibrate##fw"), "Close the panel and turn left and right for 5 s. The settings are learned\nfrom the turns.")) mgpu::framewarp::calib_start();
            ImGui::SameLine();
            ImGui::TextDisabled("close overlay, turn left/right for 5 s");
        }
        else if (ui_tip(ImGui::Button("Stop calibrating##fw"), "Stops calibrating and keeps the current settings.")) mgpu::framewarp::calib_cancel();
        char fwc[320];
        mgpu::framewarp::calib_status(fwc, sizeof fwc);
        if (fwc[0])
        {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(fwc);
            ImGui::PopTextWrapPos();
        }
        ImGui::TextDisabled("Speeds up camera turns only. Pauses in menus.");
    }

    // ---- Fork: latency and display. Everything here is written to mgpu.ini.
    // Vsync is also live; the rest are read at launch or arm, so the panel
    // compares against what this session started with and says RESTART.
    //
    // Reflex is safe to offer now. The upstream objection (the driver mode
    // outlives a crash and unticking could not undo it) was answered by V43:
    // reflex::clear_residue runs at every launch whenever ReflexApplied=1 is
    // left behind, whatever Reflex is set to.
    {
        static const char *const rn[] = { "Reflex off", "Reflex on", "Reflex on + boost" };
        const int r = mgpu::gpu1::ui_ini_read("Reflex", 0);
        snprintf(sm, sizeof sm, "%s%s", rn[(r >= 0 && r <= 2) ? r : 0],
                 mgpu::gpu1::ui_present_vsync() ? ", vsync" : "");
    }
    if (ui_section(SEC_LAT, "Latency And Display", sm))
    {
        static bool loaded = false;
        static int rfx = 0, rfx_sleep = 0, cq = 0, rw = 0, dco = -2, stg = 0;
        static int rfx0 = 0, rfx_sleep0 = 0, cq0 = 0, rw0 = 0, dco0 = -2, stg0 = 0;
        if (!loaded)
        {
            loaded = true;
            rfx       = mgpu::gpu1::ui_ini_read("Reflex", 0);
            rfx_sleep = mgpu::gpu1::ui_ini_read("ReflexSleep", 0);
            cq        = mgpu::gpu1::ui_ini_read("CopyQueue", 0);
            rw        = mgpu::gpu1::ui_ini_read("RingWindow", 0);
            dco       = mgpu::gpu1::ui_ini_read_dcomp();
            stg       = mgpu::gpu1::ui_ini_read("StageCopy", 0);
            rfx0 = rfx; rfx_sleep0 = rfx_sleep; cq0 = cq; rw0 = rw; dco0 = dco; stg0 = stg;
        }


        // Reflex on the render GPU (GPU 0).
        ImGui::TextUnformatted("Reflex");
        ImGui::SameLine();
        int r = rfx;
        if (ui_tip(ImGui::RadioButton("Off##rfx", &r, 0), "No NVIDIA Reflex on the render card. Restart to apply.") && mgpu::gpu1::ui_ini_write("Reflex", 0)) rfx = 0;
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("On##rfx", &r, 1), "NVIDIA Reflex low-latency mode on the render card. If the game has its\nown Reflex option, use one or the other. Restart to apply.") && mgpu::gpu1::ui_ini_write("Reflex", 1)) rfx = 1;
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("On + boost##rfx", &r, 2), "Reflex, plus boost: keeps the render card's clocks up.\nRestart to apply.") && mgpu::gpu1::ui_ini_write("Reflex", 2)) rfx = 2;
        ImGui::BeginDisabled(rfx == 0);
        bool sl = (rfx_sleep != 0);
        if (ui_tip(ImGui::Checkbox("Reflex sleep (shortens the render queue)", &sl), "Shortens the render queue so frames wait less. Restart to apply.") &&
            mgpu::gpu1::ui_ini_write("ReflexSleep", sl ? 1 : 0))
            rfx_sleep = sl ? 1 : 0;
        ImGui::EndDisabled();
        ImGui::TextDisabled("If the game has its own Reflex option, use one or the other.");

        // Bridge present vsync: live.
        bool vs = mgpu::gpu1::ui_present_vsync();
        if (ui_tip(ImGui::Checkbox("Bridge vsync", &vs), "Vsync on the bridge's picture. Off is lower latency but can tear. Live."))
        {
            mgpu::gpu1::ui_set_present_vsync(vs);
            (void)mgpu::gpu1::ui_ini_write("PresentVsync", vs ? 1 : 0);
        }
        ImGui::SameLine();
        ImGui::TextDisabled(vs ? "(live)" : "(live - expect tearing)");

        // LP1: one frame of present queue (needs a restart: the chain is made with it).
        {
            static int lp1 = -1;
            if (lp1 < 0) lp1 = mgpu::gpu1::ui_ini_read("PresentLatency1", 0) == 1 ? 1 : 0;
            bool on = lp1 != 0;
            if (ui_tip(ImGui::Checkbox("Low-latency present##lp1", &on), "At most one finished frame waits in Windows' queue before the screen,\ninstead of up to three: a few ms less delay. Best with G-SYNC.\nRestart to apply.") &&
                mgpu::gpu1::ui_ini_write("PresentLatency1", on ? 1 : 0))
                lp1 = on ? 1 : 0;
            ImGui::SameLine();
            ImGui::TextDisabled("(restart)");
            if (ImGui::IsItemHovered() || ImGui::IsItemActive())
                ImGui::SetTooltip("At most one finished frame waits in Windows' queue before the screen,\n"
                                  "instead of up to three: a few ms less delay. Best with G-SYNC.");
        }

        // PB2: the bridge window's buffers (needs a restart: the chain is made with them).
        {
            static int pb = -1;
            if (pb < 0) { pb = mgpu::gpu1::ui_ini_read("PresentBuffers", 6); if (pb < 2) pb = 2; if (pb > 6) pb = 6; }
            int v = pb;
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9.0f);
            if (ui_tip(ui_slider_int("Window buffers##pb", &v, 2, 6), "How many buffers the bridge window cycles through.\nMore smooth out Windows' Present stalls; 6 is the default.\nRestart to apply.") &&
                v != pb && mgpu::gpu1::ui_ini_write("PresentBuffers", v))
                pb = v;
            ImGui::SameLine();
            ImGui::TextDisabled("(restart)");
        }

        // Composition overlay. This fork accepts On with any number of displays.
        ImGui::TextUnformatted("Overlay mode");
        ImGui::SameLine();
        int d = (dco == 1) ? 1 : ((dco == -1) ? 2 : 0);
        if (ui_tip(ImGui::RadioButton("Window##dco", &d, 0), "The bridge shows its picture in a window of its own. Restart to apply.") && mgpu::gpu1::ui_ini_write("DcompOverlay", 0)) dco = 0;
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("Overlay##dco", &d, 1), "Draws on the game's own window, so the game keeps input (CTRL+ALT+F6\nhides it). Restart to apply.") && mgpu::gpu1::ui_ini_write("DcompOverlay", 1)) dco = 1;
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("Auto##dco", &d, 2), "Overlay with one monitor, window otherwise. Restart to apply.") && mgpu::gpu1::ui_ini_write_text("DcompOverlay", "auto")) dco = -1;
        ImGui::TextDisabled("overlay: draws on the game's own window and keeps input (CTRL+ALT+F6 hides it).");

        // UI6: the copy path, the queue and late-latch, folded.
        if (ui_tip(ImGui::TreeNode("Copy, Queue And Late-Latch##latmore"), "Queue guard, copy queue, GPU 0 staging, ring window and late-latch."))
        {
            // QD1: queue guard (live).
            {
                bool qd = mgpu::gpu1::ui_qd_on();
                if (ImGui::Checkbox("Queue guard (game never runs ahead of the neural card)##qd", &qd))
                    mgpu::gpu1::ui_set_qd_on(qd);
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("When the neural card falls 2+ frames behind, the game waits briefly\n"
                                      "(at most 25 ms) instead of making frames that would be skipped.\n"
                                      "Rarely acts with a Limiter that fits; logged as [MGPU][QD1].");
            }

            // Copy queue.
            ImGui::TextUnformatted("Copy queue");
            ImGui::SameLine();
            int c = cq;
            if (ui_tip(ImGui::RadioButton("Off##cq", &c, 0), "The copy into the second GPU runs on its main queue. Restart to apply.") && mgpu::gpu1::ui_ini_write("CopyQueue", 0)) cq = 0;
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("Split##cq", &c, 1), "The copy runs on a queue of its own, so it can overlap neural work when\nframes back up. Restart to apply.") && mgpu::gpu1::ui_ini_write("CopyQueue", 1)) cq = 1;
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("Gated##cq", &c, 2), "A copy queue that waits on the GPU for the frame to land, so the copy\nstarts the moment it arrives. Recommended. Restart to apply.") && mgpu::gpu1::ui_ini_write("CopyQueue", 2)) cq = 2;
            ImGui::SameLine();
            ImGui::TextDisabled("(gated recommended; late-latch needs split or gated)");

            // OPT5: GPU 0 async staging.
            bool stb = (stg != 0);
            if (ui_tip(ImGui::Checkbox("GPU 0 async staging (moves the PCIe copy off the game's queue)", &stb), "Copies each frame to a buffer on the render card first and sends it\nacross PCIe on a separate copy engine (measured 3.4 ms to 0.7 ms per\nframe). Restart to apply.") &&
                mgpu::gpu1::ui_ini_write("StageCopy", stb ? 1 : 0))
                stg = stb ? 1 : 0;

            // Ring window.
            bool rwb = (rw != 0);
            if (ui_tip(ImGui::Checkbox("Ring window (drop stale backlog)", &rwb), "When the second GPU falls behind, older waiting frames are dropped so it\nalways works on the newest. Restart to apply.") &&
                mgpu::gpu1::ui_ini_write("RingWindow", rwb ? 1 : 0))
                rw = rwb ? 1 : 0;

            // ---- OPT2: late-latch, live. Applied immediately AND written to mgpu.ini
            // so the next launch starts the same way. Before arm, the arm reads the
            // file the panel just wrote, so the two cannot disagree.
            {
            ImGui::SeparatorText("Late-Latch");
                const bool cq_ini = mgpu::gpu1::ui_ini_read("CopyQueue", 0) != 0;
                const bool usable = st.armed ? st.ll_ready : cq_ini;
                ImGui::BeginDisabled(!usable);
                // Before arm the stream has not read the file yet: show the file.
                const bool ll_now = st.armed ? st.ll_on
                                             : (mgpu::gpu1::ui_ini_read("LateLatch", 0) != 0);
                bool ll = ll_now;
                if (ui_tip(ImGui::Checkbox("Late-latch prefetch", &ll), "While the second GPU works on one frame, the newest arrived frame is\nalready copied to it. More neural fps; up to 'max age' frames of lag."))
                {
                    mgpu::gpu1::ui_set_late_latch(ll);
                    (void)mgpu::gpu1::ui_ini_write("LateLatch", ll ? 1 : 0);
                }
                ImGui::BeginDisabled(!ll_now);
                static int age = -1;
                if (age < 0 || (st.armed && !ImGui::IsAnyItemActive()))
                    age = st.armed ? (int)st.ll_age : mgpu::gpu1::ui_ini_read("LateLatchAge", 2);
                ui_tip(ui_slider_int("Max age (frames)", &age, 0, 4, "%d", ImGuiSliderFlags_AlwaysClamp), "The oldest a prefetched frame may be when it is used. 2 recommended.");
                if (ImGui::IsItemDeactivatedAfterEdit())
                {
                    mgpu::gpu1::ui_set_late_latch_age((unsigned)age);
                    (void)mgpu::gpu1::ui_ini_write("LateLatchAge", age);
                }
                ImGui::EndDisabled();
                ImGui::EndDisabled();
                if (!usable)
                    ImGui::TextDisabled("Needs CopyQueue=1 or 2 in mgpu.ini (restart to apply).");
                else if (st.ll_on && st.ll_issued > 0)
                {
                    char llt[200];
                    if (st.ll_recent_pct >= 0.0f)
                        snprintf(llt, sizeof llt, "used %.1f%% recently  |  %.1f%% of %llu since arm",
                                 (double)st.ll_recent_pct,
                                 100.0 * (double)st.ll_hits / (double)st.ll_issued, st.ll_issued);
                    else
                        snprintf(llt, sizeof llt, "used %.1f%% of %llu latched  |  too old %llu",
                                 100.0 * (double)st.ll_hits / (double)st.ll_issued,
                                 st.ll_issued, st.ll_stale);
                    ImGui::TextDisabled("%s", llt);
                }
                else
                    ImGui::TextDisabled("More neural fps; up to 'max age' frames of extra lag. 2 recommended.");
            }
            ImGui::TreePop();
        }

        const bool dco_changed = ((dco0 == 1) != (dco == 1)) || ((dco0 == -1) != (dco == -1));
        if (rfx != rfx0 || rfx_sleep != rfx_sleep0 || cq != cq0 || rw != rw0 || stg != stg0 ||
            dco_changed)
            ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f),
                               "Restart the game once to apply.");
    }

    // HD1: HDR output. Live; every control writes mgpu.ini.
    if (ui_section(SEC_HDR, "HDR", mgpu::hdr::enabled() ? "on" : "off"))
    {
        bool hd = mgpu::hdr::enabled();
        if (ImGui::Checkbox("HDR output##hd", &hd)) mgpu::hdr::set_enabled(hd);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Turns the game's SDR picture into HDR10 for an HDR monitor.\n"
                              "Needs Windows HDR on. Screenshots and video stay SDR.");
        if (mgpu::hdr::game_hdr())   // HD2
            ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f),
                               "The game's own HDR is on: its HDR picture is shown as it is.");
        ImGui::BeginDisabled(!hd);
        int pk = mgpu::hdr::peak();
        char pkf[48];
        if (pk == 0) snprintf(pkf, sizeof pkf, "monitor's (%d nits)", mgpu::hdr::peak_in_use());
        else snprintf(pkf, sizeof pkf, "%%d nits");
        if (ui_slider_int("Peak##hd", &pk, 0, 2000, pkf)) mgpu::hdr::set_peak(pk < 100 ? 0 : pk);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Brightest highlight. Far left = what the monitor reports.");
        int pw = mgpu::hdr::paper_white();
        if (ui_slider_int("Paper white##hd", &pw, 80, 500, "%d nits")) mgpu::hdr::set_paper_white(pw);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Brightness of white walls, paper and menus.");
        int hl = mgpu::hdr::highlights();
        if (ui_slider_int("Highlights##hd", &hl, 0, 100, "%d%%")) mgpu::hdr::set_highlights(hl);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("How far bright areas (sky, lights, fire) reach toward the peak.");
        int sa = mgpu::hdr::saturation();
        if (ui_tip(ui_slider_int("Saturation##hd", &sa, 50, 150, "%d%%"), "Colour saturation of the HDR picture. 100% = unchanged.")) mgpu::hdr::set_saturation(sa);
        ImGui::EndDisabled();
        const char *why = mgpu::hdr::status();
        if (why[0] != '\0') ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.2f, 1.0f), "%s", why);
    }

    {
        static const char *const pn[] = { "output", "input", "split" };
        const int p = (int)st.present_mode;
        const int sv = mgpu::gpu1::ui_screensaver_minutes();
        if (sv > 0) snprintf(sm, sizeof sm, "%s, screen saver %d min", pn[(p >= 0 && p <= 2) ? p : 0], sv);
        else        snprintf(sm, sizeof sm, "%s", pn[(p >= 0 && p <= 2) ? p : 0]);
    }
    if (ui_section(SEC_VIEW, "View And HUD", sm))
    {
        int pm = st.present_mode;
        if (ui_tip(ImGui::RadioButton("Output", &pm, 0), "Shows the neural output.")) mgpu::gpu1::ui_set_present_mode(0);
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("Input", &pm, 1), "Shows the game's frame as it arrives, before neural rendering."))  mgpu::gpu1::ui_set_present_mode(1);
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("Split", &pm, 2), "Input left of the seam, output right, same frame."))  mgpu::gpu1::ui_set_present_mode(2);
        float sp = st.split_pos;
        if (ui_tip(ui_slider_float("Seam", &sp, 0.0f, 1.0f, "%.2f"), tipf("Where the split view divides. %s and %s move it (SHIFT = coarse).", hkn(mgpu::hotkeys::A_SEAM_L), hkn(mgpu::hotkeys::A_SEAM_R))))
            mgpu::gpu1::ui_set_split_pos(sp);
        ImGui::TextDisabled("Split: input left of the seam, output right, same frame.");
        ImGui::TextDisabled("%s and %s move it with no overlay open (SHIFT = coarse); see Hotkeys.", hkn(mgpu::hotkeys::A_SEAM_L), hkn(mgpu::hotkeys::A_SEAM_R));
        // ST1: the status lines on the FPS HUD (StatusHud in mgpu.ini). Live.
        {
            bool sh = mgpu::gpu1::ui_status_hud();
            if (ui_tip(ImGui::Checkbox("Status on the FPS HUD", &sh), "Adds lines under the FPS HUD: neural state, neural frames, last NGX\nresult, frame generator and hook.")) mgpu::gpu1::ui_set_status_hud(sh);
            ImGui::SameLine();
            bool bh = mgpu::gpu1::ui_bus_hud();   // BW3
            if (ImGui::Checkbox("Log bus traffic", &bh)) mgpu::gpu1::ui_set_bus_hud(bh);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Writes the bus traffic (GB/s sent and received) to ReShade.log every 10 s.\n"
                                  "It is shown live on the ADVANCED FPS HUD (third press of %s).", hkn(mgpu::hotkeys::A_FPS_HUD));
            ImGui::TextDisabled("Neural state, neural frames, last NGX result, frame generator, hook.");
            ImGui::TextDisabled("Shown under the FPS lines; %s hides the whole HUD.", hkn(mgpu::hotkeys::A_FPS_HUD));
        }
        // CK1: clock and stopwatch, top-right.
        {
            bool ck = mgpu::gpu1::ui_clock();
            if (ui_tip(ImGui::Checkbox("Clock", &ck), tipf("A clock at the top right. %s.", hkn(mgpu::hotkeys::A_CLOCK)))) mgpu::gpu1::ui_set_clock(ck);
            ImGui::SameLine();
            bool sw = mgpu::gpu1::ui_stopwatch();
            if (ui_tip(ImGui::Checkbox("Stopwatch", &sw), tipf("A stopwatch at the top right, starting at 0. %s.", hkn(mgpu::hotkeys::A_STOPWATCH)))) mgpu::gpu1::ui_set_stopwatch(sw);
            ImGui::TextDisabled("Top-right. %s / %s (see Hotkeys). Stopwatch starts at 0.", hkn(mgpu::hotkeys::A_CLOCK), hkn(mgpu::hotkeys::A_STOPWATCH));
        }
        // SV1: screen saver.
        {
            static const int mins[] = { 0, 1, 2, 5, 10, 15, 30, 60 };
            static const char *const names[] = { "Off", "1 min", "2 min", "5 min", "10 min", "15 min", "30 min", "60 min" };
            const int cur = mgpu::gpu1::ui_screensaver_minutes();
            int sel = 0;
            for (int i = 0; i < 8; ++i) if (mins[i] == cur) sel = i;
            // UI5: label first, each list as wide as its longest entry.
            const float arrow = ImGui::GetFrameHeight() + ImGui::GetStyle().FramePadding.x * 2.0f;
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("Screen saver");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(ImGui::CalcTextSize("60 min").x + arrow);
            if (ImGui::Combo("##sv", &sel, names, 8)) mgpu::gpu1::ui_set_screensaver_minutes(mins[sel]);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("For OLED monitors: after this long with no mouse, keyboard or controller\n"
                                  "input, the picture is covered. Any input brings it back. The game keeps\n"
                                  "running underneath, so pause it first. Never while this panel is open.");
            ImGui::SameLine();
            int sty = mgpu::gpu1::ui_screensaver_style();
            ImGui::BeginDisabled(cur == 0);
            ImGui::SetNextItemWidth(ImGui::CalcTextSize("Drifting logo").x + arrow);
            static const char *const styles[] = { "Black", "Drifting logo" };
            if (ui_tip(ImGui::Combo("##svs", &sty, styles, 2), "Black, or a dim ATOMIC MGPU BRIDGE logo drifting across the screen.")) mgpu::gpu1::ui_set_screensaver_style(sty);
            ImGui::EndDisabled();
        }
    }

    // ---- SS1 / VR1 / BM1 / BM2: screenshots, video, benchmark ----
    if (ui_section(SEC_CAP, "Screenshots, Video And Benchmark",
                   mgpu::capture::recording_state() != 0 ? "recording"
                   : mgpu::capture::sweep_state() != 0 ? "sweep running"
                   : mgpu::capture::bench_state() != 0 ? "benchmark running" : ""))
    {
        if (ui_tip(ImGui::Button("Screenshot"), tipf("Saves a PNG of what the bridge shows to mgpu\\captures. %s.", hkn(mgpu::hotkeys::A_SCREENSHOT)))) mgpu::capture::request_screenshot();
        ImGui::SameLine();
        const int rs = mgpu::capture::recording_state();
        if (ui_tip(ImGui::Button(rs != 0 ? "Stop recording" : "Record video"), tipf("Records an MP4 (H.264 on the second GPU's encoder) with the game's\naudio. %s.", hkn(mgpu::hotkeys::A_RECORD)))) mgpu::capture::toggle_recording();
        ImGui::SameLine();
        const int bs = mgpu::capture::bench_state();
        if (ui_tip(ImGui::Button(bs != 0 ? "Stop benchmark" : "Run benchmark"), tipf("A timed run: average fps, 1%% and 0.1%% lows, pacing and the latency the\nmod adds, saved to mgpu\\benchmarks\\results.csv. %s.", hkn(mgpu::hotkeys::A_BENCH)))) mgpu::capture::toggle_benchmark();
        ImGui::SameLine();
        if (ui_tip(ImGui::Button("Open folder"), "Opens the folder where screenshots, videos and benchmarks are saved."))
        {
            wchar_t d[MAX_PATH * 2] = {};
            if (mgpu::capture::base_folder(d, MAX_PATH * 2))
                ShellExecuteW(nullptr, L"open", d, nullptr, nullptr, SW_SHOWNORMAL);
        }
        ImGui::TextDisabled("Takes what the bridge shows: neural output and generated frames (FPS HUD optional).");

        int rsec = mgpu::capture::record_seconds();
        if (ui_tip(ui_slider_int("Video length limit (s, 0 = until stopped)", &rsec, 0, 600), "Recording stops after this many seconds. 0 = until stopped."))
            mgpu::capture::set_record_seconds(rsec);
        int rf = mgpu::capture::record_fps();
        ImGui::TextUnformatted("video frame rate:");
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("Every frame shown##rf", rf == 0), "Records every frame shown, generated frames included. At 4K, H.264 is\nlimited to about 60 fps: a higher rate drops to 120/60/30 by itself."))  mgpu::capture::set_record_fps(0);
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("30##rf", rf == 30), "Records at 30 fps."))   mgpu::capture::set_record_fps(30);
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("60##rf", rf == 60), "Records at 60 fps."))   mgpu::capture::set_record_fps(60);
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("120##rf", rf == 120), "Records at 120 fps.")) mgpu::capture::set_record_fps(120);
        int rc = mgpu::capture::record_codec();   // VR2
        ImGui::TextUnformatted("video format:");
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("H.264##rc", rc == 0), "Plays everywhere. At 4K, about 60 fps at most.")) mgpu::capture::set_record_codec(0);
        ImGui::SameLine();
        if (ui_tip(ImGui::RadioButton("H.265 (HEVC)##rc", rc == 1), "Higher frame rates at 4K and smaller files. Some players need Windows'\nHEVC Video Extensions to play it. Falls back to H.264 if refused.")) mgpu::capture::set_record_codec(1);
        bool ra = mgpu::capture::record_audio();
        if (ui_tip(ImGui::Checkbox("Record game audio", &ra), "Records the game's own sound with the video.")) mgpu::capture::set_record_audio(ra);
        bool sh = mgpu::capture::screenshot_hud();
        if (ui_tip(ImGui::Checkbox("Screenshots include the FPS HUD", &sh), "Draws the FPS HUD into screenshots.")) mgpu::capture::set_screenshot_hud(sh);
        ImGui::SameLine();
        bool rh = mgpu::capture::record_hud();
        if (ui_tip(ImGui::Checkbox("Video includes the FPS HUD", &rh), "Draws the FPS HUD into videos.")) mgpu::capture::set_record_hud(rh);

        int bsec = mgpu::capture::bench_seconds();
        if (ui_tip(ui_slider_int("Benchmark length (s)", &bsec, 5, 300), "How long the measured part of a benchmark runs.")) mgpu::capture::set_bench_seconds(bsec);
        int bd = mgpu::capture::bench_delay();
        if (ui_tip(ui_slider_int("Benchmark countdown (s)", &bd, 0, 10), "Seconds before measuring starts, to close the panel and get ready.")) mgpu::capture::set_bench_delay(bd);
        // BM3: the sweep
        {
            const bool swr = mgpu::capture::sweep_state() != 0;
            int stp = 0, stps = 0; mgpu::capture::sweep_progress(&stp, &stps);
            char bl[64];
            if (swr) snprintf(bl, sizeof bl, "Stop sweep (%d/%d)###swb", stp + 1 > stps ? stps : stp + 1, stps);
            else     snprintf(bl, sizeof bl, "Run sweep###swb");
            if (ui_tip(ImGui::Button(bl), tipf("Runs the benchmark once per configuration below, round after round, and\n"
                       "writes one table to mgpu\\benchmarks\\MGPU_sweep_*.txt. Your settings are not\n"
                       "changed (mgpu.ini is left alone and they come back at the end). %s.", hkn(mgpu::hotkeys::A_SWEEP))))
                mgpu::capture::toggle_sweep();
            ImGui::SameLine();
            static char sl[400] = {};
            static bool sl_loaded = false;
            static bool sl_bad = false;
            if (!sl_loaded) { sl_loaded = true; mgpu::capture::sweep_list(sl, sizeof sl); }
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 18.0f);
            if (ui_tip(ImGui::InputText("##swl", sl, sizeof sl, ImGuiInputTextFlags_EnterReturnsTrue),
                       "Configurations, comma separated: generator:LIMITERxMULTIPLIER.\n"
                       "amd = AMD FSR 3 (2-4x), nv = NVIDIA DLSS FG (2-6x). Press Enter to save.\n"
                       "Optional neural resolution per configuration: @60 holds 60%, @dyn runs\n"
                       "dynamic resolution, @b8 dynamic with an 8 ms NR time budget.\n"
                       "Example: amd:40x4,amd:50x3,nv:40x4,nv:50x3 or nv:40x4@60,nv:40x4@dyn,nv:40x4@b8"))
                sl_bad = !mgpu::capture::set_sweep_list(sl);
            if (sl_bad) { ImGui::SameLine(); ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.4f, 1.0f), "not saved - check it"); }
            int sws = mgpu::capture::sweep_seconds();
            if (ui_tip(ui_slider_int("Sweep: measured per step (s)", &sws, 5, 120), "Seconds measured per configuration per round.\nWith input replay on, each step replays the path instead."))
                mgpu::capture::set_sweep_seconds(sws);
            int swt = mgpu::capture::sweep_settle();
            if (ui_tip(ui_slider_int("Sweep: settle after a switch (s)", &swt, 2, 30), "Seconds after each switch that are not measured, so the new\ngenerator and dynamic resolution can settle."))
                mgpu::capture::set_sweep_settle(swt);
            int swn = mgpu::capture::sweep_rounds();
            if (ui_tip(ui_slider_int("Sweep: rounds", &swn, 1, 10), "How many times the whole list runs. Rounds are merged per configuration;\nmore rounds = fairer when the scene changes (a fly-through benchmark)."))
                mgpu::capture::set_sweep_rounds(swn);
            int swnr = mgpu::capture::sweep_nr();   // BM5
            if (ui_tip(ui_slider_int("Sweep: hold neural resolution (%)", &swnr, 0, 90, swnr == 0 ? "off (dynamic)" : "%d%%"),
                       "Holds dynamic resolution at this % for the whole sweep, so every configuration is\n"
                       "compared at the same picture quality and no step inherits the scale the one before\n"
                       "left. 0 = leave it dynamic. It is let go when the sweep ends."))
                mgpu::capture::set_sweep_nr(swnr);
        }
        bool br = mgpu::capture::bench_replay();
        if (ui_tip(ImGui::Checkbox("Use input replay (repeatable runs)", &br), "Every benchmark replays the recorded keyboard and mouse path, so runs\ncan be compared. Single-player games only.\n"
                                                                          "The countdown waits until this overlay is closed; Esc, the mouse\nor opening the overlay stops a replay.")) mgpu::capture::set_bench_replay(br);
        double ps = 0.0; unsigned pe = 0;
        if (mgpu::replay::has_path(&ps, &pe))
            ImGui::TextDisabled("Input path for this game: %.1f s, %u events. With replay on, the run lasts as long as the path.", ps, pe);
        else
            ImGui::TextDisabled("No input path recorded for this game yet.");
        if (ui_tip(ImGui::Button(mgpu::replay::recording() ? "Stop recording input path" : "Record input path"), tipf("Records a keyboard and mouse path for benchmark replay. %s.", hkn(mgpu::hotkeys::A_PATH))))
            mgpu::replay::toggle_record();
        ImGui::TextDisabled("Best with the hotkey: start, close this overlay, walk or pan, press it again.");
        ImGui::TextDisabled("Turn off Windows \"Enhance pointer precision\" so mouse turns repeat exactly.");

        char m1[420] = {}, m2[320] = {};
        mgpu::capture::last_message(m1, sizeof m1);
        mgpu::replay::last_message(m2, sizeof m2);
        if (m1[0]) ImGui::TextWrapped("%s", m1);
        if (m2[0]) ImGui::TextWrapped("%s", m2);
    }

    // ====================== BOX 2: DLSS AND REFLEX ======================
    //
    // READ-ONLY, AND THAT IS A DECISION RATHER THAN AN OMISSION. Quality,
    // preset and R are baked into an NGX feature handle at arm time. Changing
    // one means releasing and rebuilding that handle mid-stream: a 200-450 ms
    // stall on the bridge thread, down a teardown path that has crashed
    // before. These are set in mgpu.ini and take effect on the next arm.
    if (st.armed || st.summarised) snprintf(sm, sizeof sm, "%s", st.sr_on ? "running" : "off");
    else snprintf(sm, sizeof sm, "%s", mgpu::gpu1::ui_ini_read("SRUpscale", 0) != 0 ? "on" : "off");
    if (ui_section(SEC_DLSS, "DLSS On The Second GPU", sm))
    {
        char dl[300];

        // ================= BEFORE ARM: THE SETTINGS MENU =================
        //
        // EVERY CONTROL HERE WRITES mgpu.ini IMMEDIATELY, and the arm reads
        // that file, so a change made before arming applies to THIS session
        // with no restart. That is the whole reason the menu is worth having,
        // and the reason AutoArm holds while this panel is open.
        //
        // Only settings a user should touch are here. Passes, Depth, MVec and
        // CopyQueue stay out on purpose: they are pipeline internals, and each
        // one can produce a configuration nobody can support from a bug report.
        if (!st.armed && !st.summarised)
        {
            // V26. Reflex is not read here - that control is gone. SRScale IS,
            // because the mode buttons below now write it.
            static bool m_loaded = false;
            static bool m_sr = false;
            static int  m_preset = 0, m_mode = 2;
            // V27: the match-game toggle, and a restart breadcrumb.
            //
            // m_match is DERIVED from SRScale rather than stored in a key of
            // its own. SRScale=0 already means "inherit R from the game's
            // render extent" and there is no second meaning for it, so a
            // separate ini key would be a second source of truth for one fact
            // - which is how SRScale and SRMvLowRes got out of step in the
            // first place. Read it, do not store it.
            static bool m_match = false;
            if (!m_loaded)
            {
                m_loaded = true;
                m_sr     = (mgpu::gpu1::ui_ini_read("SRUpscale", 0) != 0);
                m_preset = mgpu::gpu1::ui_ini_read("SRPreset", 0);
                m_mode   = mgpu::gpu1::ui_ini_read("SRQuality", 2);
                m_match  = (mgpu::gpu1::ui_ini_read("SRScale", 0) == 0);
            }

            // ---- V26: THE MODE SETS R. THE SAME LADDER THE ARMED VIEW USES ----
            //
            // quality 67, balanced 58, performance 50 - percent per axis, and
            // 67 is DLSS Quality's own ratio. Identical to the armed view's
            // APPLY and to stream_state::AUTO_LADDER, because three different
            // ladders in one add-on is how a setting stops meaning anything.
            //
            // WHY THIS REPLACES THE DLAA TOGGLE ENTIRELY. Until now R was
            // INHERITED from the game's render extent, so if the title was
            // rendering at native - DLAA, or no DLSS at all - there was
            // nothing smaller to enlarge and every button in this box did
            // nothing. Four of the five titles measured 2026-09-13 were in
            // exactly that state. The user saw a DLSS section with modes and
            // presets that changed nothing, and a separate "DLAA mode" toggle
            // whose relationship to it was not guessable.
            //
            // With R chosen here, the modes mean the same thing on every
            // title whatever the game's own DLSS is set to, and the DLAA
            // concept disappears from the interface because it was never a
            // mode - it was the absence of one.
            //
            // SRMvLowRes RIDES WITH THE SCALE, ALWAYS. The flag without the
            // scale is the combination that returned FAIL_PlatformError on
            // 2026-09-12. They are one setting and they are written together
            // in every path below.
            //
            // ---- V27: AND THE MATCH-GAME BRANCH WRITES THE OTHER PAIR ----
            //
            // Ledger 6k measured two configurations and they are both valid:
            //
            //   SRScale=67 SRMvLowRes=1   R is ours. Works on every title,
            //                             including one rendering at native.
            //                             The default, and cheaper.
            //   SRScale=0  SRMvLowRes=0   R is the game's own render extent,
            //                             so the vectors ARE at R and MV_Scale
            //                             is untouched. Only does anything
            //                             when the game is itself upscaling.
            //
            // 6k's A/B: evaluate 6.492 ms against 7.459 ms, and L2 10.34
            // against 11.40. That ~1 ms is the AREA, not the flag - run A's R
            // was the game's 1485x835 against run B's 1280x720. The flag
            // itself is a boolean and a scale handed to DLSS.
            //
            // 6k also recorded that mode 0 with the vectors NOT at R crashed
            // at arm, which is why the pair is written together here and why
            // the toggle cannot produce the third combination.
            const auto write_mode = [](int mode)
            {
                mgpu::gpu1::ui_ini_write("SRQuality", mode);
                if (m_match)
                {
                    mgpu::gpu1::ui_ini_write("SRScale",    0);
                    mgpu::gpu1::ui_ini_write("SRMvLowRes", 0);
                }
                else
                {
                    const int scale = (mode == 2) ? 67 : ((mode == 1) ? 58 : 50);
                    mgpu::gpu1::ui_ini_write("SRScale",    scale);
                    mgpu::gpu1::ui_ini_write("SRMvLowRes", 1);
                }
            };

            ImGui::SeparatorText("SECOND GPU");
            // V27. BEFORE THE CONTROLS, for the reason the V12 block below
            // records: a warning printed after the buttons arrives too late
            // for the person who already clicked one. Everything here writes
            // mgpu.ini on the click, and mgpu.ini is read when the stream
            // ARMS - so nothing in this section changes a running session.
            if (ui_tip(ImGui::Checkbox("Enable DLSS on GPU 1", &m_sr), "Neural rendering runs at a reduced resolution and DLSS on the second GPU\nenlarges it back. Read when the bridge starts."))
            {
                mgpu::gpu1::ui_ini_write("SRUpscale", m_sr ? 1 : 0);
                // Turning it on must leave a usable R behind even when the
                // ini came from 0.1.0 and has SRScale=0 in it. write_mode
                // honours m_match, so an ini that already said SRScale=0 comes
                // back with the toggle on rather than being silently reset.
                if (m_sr) write_mode(m_mode);
            }
            ImGui::TextDisabled("Neural rendering runs at a reduced resolution, DLSS enlarges it back.");
            ImGui::TextDisabled("Works whatever the game's own DLSS is set to, including off.");

            // ---- V27: GREYED, NEVER HIDDEN ----
            //
            // These used to be inside "if (m_sr)", so with DLSS on GPU 1 off
            // the whole box vanished. People running it once on a title at
            // DLAA never learned the controls existed at all - they saw an
            // empty section and concluded there was nothing to set. Greying
            // shows what is there and why it is not doing anything, which is
            // the thing a hidden control can never say.
            ImGui::Spacing();
            // ---- R167: "DLSS IS DISABLED" WAS A CLAIM ABOUT THE WRONG DLSS ----
            //
            // m_sr is OUR Super Resolution feature on GPU 1 - the thing the
            // add-on creates - and nothing else. The old text read "DLSS on
            // GPU 1 is DISABLED", which a person running the game at DLSS
            // Quality reads as a statement that DLSS is off. It is not: their
            // game's DLSS is running normally on GPU 0 and the add-on has no
            // opinion about it. The only fact here is that this run did not
            // ask for a second Super Resolution pass on the bridge, so none
            // was created.
            //
            // The word DISABLED goes too. Nothing failed and nothing was
            // turned off - it was never requested, which is a different
            // sentence and the one the person can act on.
            // ---- R170: THIS LINE REPORTS THE GAME, NOT OUR FEATURE ----
            //
            // It has carried the wrong subject through three rewrites. m_sr is
            // the ini, st.sr_on is our feature on GPU 1, and neither belongs
            // at the top of this box - the Super resolution section below
            // already reports the feature, and saying it twice in different
            // words is what turned one fact into a paragraph.
            //
            // What the person needs here is the one thing they cannot see from
            // inside this panel and that everything else depends on: IS THE
            // GAME AT DLSS OR AT DLAA. One line, read live from the game's own
            // declaration, and silent when the game has not said yet.
            {
                const int nat = mgpu_game_is_native();
                if (nat == 1)
                    ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "Game is at DLAA.");
                else if (nat == 0)
                    ImGui::TextColored(ImVec4(0.45f, 0.85f, 0.45f, 1.0f), "Game is at DLSS.");
            }

            ImGui::BeginDisabled(!m_sr);

            // SP1 (IN96): the preset row named the models, not only their
            // letters - the user asked what K/L/M were. Two rows so the
            // longer labels fit the panel's width. Same values, same key.
            ImGui::TextUnformatted("Model (preset)");
            if (ui_tip(ImGui::RadioButton("Title default##p", m_preset == 0),
                       "Whatever DLSS picks for this game."))
            { m_preset = 0;  mgpu::gpu1::ui_ini_write("SRPreset", 0); }
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("K - Transformer##p", m_preset == 11),
                       "DLSS 4 model: sharp and steady in motion.\nA good all-round choice."))
            { m_preset = 11; mgpu::gpu1::ui_ini_write("SRPreset", 11); }
            if (ui_tip(ImGui::RadioButton("L - Transformer 2 (Ultra Perf.)##p", m_preset == 12),
                       "Second-generation model, tuned for Ultra Performance.\nThe heaviest to run."))
            { m_preset = 12; mgpu::gpu1::ui_ini_write("SRPreset", 12); }
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("M - Transformer 2 (Perf.)##p", m_preset == 13),
                       "Second-generation model, tuned for Performance."))
            { m_preset = 13; mgpu::gpu1::ui_ini_write("SRPreset", 13); }
            ImGui::TextDisabled("Takes effect at the next game start. A DLSS file without the model uses its own.");
            if (mgpu::gpu1::ui_rs_recon() != 0)
                ImGui::TextDisabled("Not used now: Rebuild is 'residual', so DLSS on this card does not enlarge the picture.");

            // ---- MATCH GAME, BEFORE THE MODE ROW ----
            //
            // It comes first because it decides whether the mode row means
            // anything, and the V12 block further down this file records what
            // happens otherwise: "SAY IT BEFORE THE BUTTONS, NOT AFTER... the
            // first person to use this panel clicked a preset, saw no change,
            // and reasonably concluded the control was broken."
            // Two named modes rather than a checkbox, because they are two
            // ways of choosing R and neither is an option on the other. Both
            // write SRScale and SRMvLowRes through write_mode, so the pair can
            // never be set independently - the combination that crashed at arm
            // on 2026-09-12 is unreachable from this panel.
            ImGui::TextUnformatted("Upscaling");
            if (ui_tip(ImGui::RadioButton("Native Upscaling", m_match), "Upscales from the game's own render resolution. Higher quality; needs the\ngame's own DLSS upscaling on (not DLAA)."))
            { m_match = true;  write_mode(m_mode); }
            ImGui::TextDisabled("Upscales from the game's own render resolution. Higher quality.");

            if (ui_tip(ImGui::RadioButton("Custom scale", !m_match), "Neural rendering runs at a percentage you choose. Works at DLAA."))
            { m_match = false; write_mode(m_mode); }
            ImGui::TextDisabled("NR runs at a percentage you choose. Works at DLAA.");

            // Greyed rather than hidden, for the same reason as the block
            // above: all three write SRScale, Native Upscaling overrides it,
            // and a row that disappears teaches nobody it was ever an option.
            ImGui::BeginDisabled(m_match);
            ImGui::TextUnformatted("Mode  ");
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("Quality##m", m_mode == 2), "Neural rendering at 67% of the display."))
            { m_mode = 2; write_mode(2); g_custom_pct = 67; }
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("Balanced##m", m_mode == 1), "Neural rendering at 58% of the display."))
            { m_mode = 1; write_mode(1); g_custom_pct = 58; }
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("Performance##m", m_mode == 0), "Neural rendering at 50% of the display."))
            { m_mode = 0; write_mode(0); g_custom_pct = 50; }
            ImGui::TextDisabled("Sets the resolution neural rendering runs at, the way DLSS does:");
            ImGui::TextDisabled("quality 67%%, balanced 58%%, performance 50%% of the display.");
            (void)draw_custom_scale_slider("scale##cs_pre");
            ImGui::EndDisabled();
            if (m_match)
                ImGui::TextDisabled("Greyed: Native Upscaling is on, so the game chooses the resolution.");

            // V28: THE OLD NOTICE IS GONE. It said "if you see ghosting or
            // smearing in motion, turn this off", written when this section
            // had one toggle and "this" could only mean SR. With Native and
            // Experimental named above it, "this" no longer has one referent,
            // and both blurbs already carry the honest framing and the ask for
            // reports. A warning nobody can resolve to a control is noise.

            ImGui::EndDisabled();



            // ---- V26: THERE IS NO "DLAA MODE" ANY MORE, AND THAT IS THE FIX ----
            //
            // V24 removed the DLAA toggle on the grounds that SRScale=50 plus
            // SRMvLowRes=1 was the only panel setting that had ever produced
            // FAIL_PlatformError, and that the V42 guard fixing it had never
            // completed a run. BOTH HALVES OF THAT WERE STALE.
            //
            // The FAIL_PlatformError had one cause - the old guard forcing
            // MVLowRes on with no MV_Scale correction when the vectors were at
            // the display extent - and V42 fixed it. The guard is not unproven
            // either: it took the correct branch on Dawnwalker on 2026-09-13,
            // and a full 6000-frame run at SRScale=50 arrived at
            // "CreateFeature(SuperSampling) Success | R=1280x720 -> D=2560x1440,
            // MVLowRes=1, MVScale fix 0.5000/0.5000" with zero ghosting at
            // 42 fps on GPU 0 - which is the HARD case for ghosting, not the
            // easy one. Every DLAA attempt that failed before that died in
            // CreateFeature(Reserved18), which was the unrelated cubin crash.
            //
            // So DLAA does not come back as a toggle, because it was never a
            // mode. It was the state of having no R of our own. The mode
            // buttons above now choose R on every title, so the controls mean
            // the same thing whatever the game's DLSS is set to, and the thing
            // that used to need a second confusing switch is just the default.
            //
            // FORCE REFLEX stays out, and the reason is a one-way door. The
            // driver mode is PER DEVICE and survives the process, so a launch
            // that crashes leaves GPU 0 in low latency with nothing to undo
            // it - restore() only ever runs from stream_shutdown(), and all
            // three of its call sites are clean-exit paths. Worse still,
            // restore() is gated on `applied`, which is only set when
            // Reflex=1 engaged, so a user who ticks this, crashes, and then
            // UNTICKS IT to be safe has made the residue permanent. A toggle
            // whose off position cannot undo its on position is a trap, and
            // it is not shipping in a panel.
            //
            // The Reflex key still exists in mgpu.ini for our own testing. It
            // is simply not one click away for someone who has no idea what it
            // does. When the residue is self-healing it can come back.
            //
            // ---- ONE RULE, AND IT IS NEVER WRONG ----
            //
            // Everything left in this panel is read AT ARM, so arming is
            // technically enough for it. The panel still says RESTART, because
            // one rule that is sometimes stronger than needed beats two rules
            // where the reader has to work out which one applies. "Applied
            // when you arm" is not a sentence a non-native reader should have
            // to decode to find out whether their setting took.
            ImGui::Separator();
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                               "Saved automatically. RESTART THE GAME to use these settings.");
            ImGui::TextDisabled("The file is mgpu.ini, next to the game's exe.");

            ImGui::Spacing();
            if (ui_tip(ImGui::Button("  START NOW  "), "Starts the bridge now with the settings above.")) mgpu::gpu1::ui_request_arm();
            ImGui::SameLine();
            ImGui::TextDisabled("starts the bridge with the settings already saved");
        }
        else
        {
        // NOT a return above: this block sits inside BeginChild, and returning
        // from here would skip EndChild and leave ImGui's stack unbalanced for
        // the rest of the frame. An else costs one brace and cannot do that.
        // ---- R159: THE THIRD SR STATUS BLOCK, AND IT WAS STILL GUESSING ----
        //
        // R153 stopped two places in this panel asserting DLAA without
        // checking. This was the third and it was missed, so the readout kept
        // saying "the game already renders at display resolution" whatever the
        // reason - including after the person had changed the game to a DLSS
        // preset, at which point it is simply false.
        //
        // MEASURED 2026-09-17: launch at a DLSS preset and switch to DLAA and
        // the panel reads correctly; launch at DLAA and switch to a preset and
        // it does not, because SR NEVER CREATED. That asymmetry is real and it
        // is not a defect - stream_sr_create runs ONCE, at arm, and the
        // refusal sets sr_on to 0 with no retry path. Nothing in this panel
        // said so, which is why it read as the add-on losing track of DLSS.
        // The restart is now stated where the state is, not left to be
        // inferred from two launches.
        ImGui::SeparatorText("Super Resolution");
        // NO2: with the neural stage off these settings do nothing, so they
        // are greyed out (the monitor scaling below still applies).
        if (!st.neural)
            ImGui::TextDisabled("Neural stage is off - these apply when it is on.");
        ImGui::BeginDisabled(!st.neural);
        if (!st.sr_requested)
        {
            ImGui::TextDisabled("Off. Tick the box in the DLSS Super Resolution section above.");
        }
        else if (!st.sr_on)
        {
            // R175. The stats readout says the state and points at the log.
            // The what-to-do lives in the Super Resolution box above and is
            // not repeated here in different words - one fact, one place.
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                               "Requested but not running - see [MGPU][C2-SR] in the log.");
            if (mgpu_game_is_native() == 1)
                ImGui::TextDisabled("The game is at DLAA.");
            ImGui::TextDisabled("Created once, at arm. Restart to retry.");
            // RS1: at DLAA there is no smaller game extent to use - pick one here.
            {
                static int ps = -1;
                if (ps < 0) ps = (st.sr_scale_pct > 0) ? (int)st.sr_scale_pct : 67;
                if (ui_tip(ui_slider_int("Resolution scale##pre", &ps, 33, 90, "%d%%"), "The share of the display resolution neural rendering runs at. Needed at\nDLAA. Restart to apply."))
                    (void)mgpu::gpu1::ui_ini_write("SRScale", ps);
                ImGui::TextDisabled("Saved as SRScale; restart to apply. Needed at DLAA.");
            }
        }
        else
        {
            // UI3: show the size NR runs at NOW. st.sr_w/h are the textures'
            // size (made at SRDynMax when dynamic is on), so the line read
            // 2048x1152 (80%) even while NR ran at 67% or a lower dynamic step.
            unsigned rw = st.sr_w, rh = st.sr_h;
            {
                const float dn = mgpu::gpu1::ui_dr_now();
                const int fgx = mgpu::gpu1::ui_frame_gen();   // DR6: AMD too
                const bool dr_live = mgpu::gpu1::ui_dr_on() && dn > 0.0f && (fgx == 4 || fgx == 3)
                                     && !mgpu::gpu1::ui_res_changed();   // RC1
                double pct = 0.0;
                if (dr_live) pct = dn;
                else if (st.sr_scale_pct != 0u) pct = (double)st.sr_scale_pct;
                if (pct > 0.0 && st.out_w > 0u && st.out_h > 0u)
                {
                    const unsigned cw = (unsigned)((double)st.out_w * pct / 100.0 + 0.5) & ~1u;
                    const unsigned ch = (unsigned)((double)st.out_h * pct / 100.0 + 0.5) & ~1u;
                    if (cw > 0u && ch > 0u && cw <= st.sr_w && ch <= st.sr_h) { rw = cw; rh = ch; }
                }
            }
            snprintf(dl, sizeof dl, "%ux%u  ->  %ux%u   (%.2f Mpx -> %.2f Mpx)",
                     rw, rh, st.out_w, st.out_h,
                     (double)rw * (double)rh / 1000000.0,
                     (double)st.out_w * (double)st.out_h / 1000000.0);
            ImGui::TextUnformatted(dl);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Neural rendering size now -> DLSS Super Resolution output.\n"
                                  "NIS / FSR 1 then enlarge it to the monitor.");

            static const char *qn[] = { "Max Perf", "Balanced", "Max Quality",
                                        "Ultra Perf", "Ultra Quality", "DLAA" };
            const int qi = (st.sr_quality >= 0 && st.sr_quality < 6) ? st.sr_quality : 1;
            snprintf(dl, sizeof dl, "quality %s   preset %s   R %s",
                     qn[qi],
                     (st.sr_preset == 0) ? "title default" : "forced",
                     (st.sr_scale_pct == 0) ? "inherited from the game"
                                            : "chosen by SRScale");
            ImGui::TextUnformatted(dl);

            snprintf(dl, sizeof dl, "snippet  %s%s",
                     st.sr_snippet_driver ? "DRIVER's copy" : "the game's own copy",
                     (st.sr_snippet_requested && !st.sr_snippet_driver)
                         ? "  (driver copy asked for but not found)" : "");
            ImGui::TextUnformatted(dl);
            if (!st.sr_snippet_driver)
                ImGui::TextDisabled("Preset availability is whatever that DLL carries - an old one lacks K.");

            snprintf(dl, sizeof dl, "motion vectors  mode %u, flag %s, MV scale x%.4f/%.4f",
                     st.sr_mv_mode, st.sr_mv_lowres ? "ON" : "off",
                     st.sr_mv_fix_x, st.sr_mv_fix_y);
            ImGui::TextUnformatted(dl);
            if (st.sr_mv_mode == 1)
                ImGui::TextDisabled("Mode 1: vectors at the reduced size (Custom scale).");   // UI2
            // PW1: mode 2 has been the measured-correct default since R180 (0.2.4);
            // the red "ghosted" warning predated that and was stale.
            else if (st.sr_mv_mode == 2)
                ImGui::TextDisabled("Mode 2 (default): flag follows the vectors' own size.");
        }

        // ---- V28: THE REFLEX READOUT IS GONE, AND IT IS NOT COMING BACK ----
        //
        // It printed "driver reported before X after Y" from GetSleepStatus,
        // and that call cannot see the TITLE'S OWN Reflex. A game with Reflex
        // enabled in its own settings produced a reading indistinguishable
        // from one where this add-on had set it - so the line was reporting a
        // fact it does not have access to.
        //
        // The panel already admitted the readout was unreliable in two
        // TextDisabled lines beneath it. A number with a disclaimer saying not
        // to believe it is worse than no number: it still anchors the reader,
        // and a bug report quoting it costs a session to unpick.
        //
        // Reflex itself is unchanged - the key still works, it is still 0.3.0,
        // and the GPU 0 queue figure above is the honest instrument. The
        // ordinals and the run C result are in ledger 6l.

        // ---- V12: THE CONTROLS. STAGE AND COMMIT. ----
        //
        // Quality and preset are baked into the NGX feature handle when it is
        // created, so neither can be a live slider: changing one means
        // releasing that handle and building a new one. So the radio buttons
        // stage a choice and APPLY commits it - the rebuild happens at the top
        // of the next poll on the bridge thread, which is the only moment GPU 1
        // has nothing outstanding.
        //
        // R DOES NOT CHANGE with either value, so nothing R-sized is rebuilt:
        // not the transport, not the ring, not the neural stage. That is
        // exactly why these two are safe to expose and why the DLAA lever
        // below is not.
        // ---- V31: THIS SECTION IS NEVER HIDDEN ----
        //
        // It used to be "if (st.sr_on)", so with super resolution off the
        // whole block vanished from the ARMED view - and that is the view
        // almost everyone sees, because AutoArm=1 arms the stream within
        // seconds of the game presenting. Someone opening the panel with Home
        // on a title where SR was off found no quality or preset controls at
        // all, and no way to learn they existed.
        // ---- V73: THE TWO RESTART-ONLY CONTROLS, MOVED UP HERE ----
        //
        // These used to sit in a second box further down, alongside a DUPLICATE
        // set of preset and quality radios. Two boxes with the same radios, only
        // one of which did anything in the running session, and the code knew:
        // the old comment said "separate live Change quality or preset block
        // further up". The duplicates are gone. What is left here is the two
        // controls that genuinely cannot take effect until the game restarts,
        // placed immediately above the live box so the order on screen matches
        // the order you use them in: turn it on, restart once, then tune live.
        {
            static bool ini_loaded = false;
            static bool want_sr = false;
            static bool want_match = true;
            static int  want_m = 2;
            static bool wrote_any = false;
            if (!ini_loaded)
            {
                ini_loaded = true;
                want_sr    = (mgpu::gpu1::ui_ini_read("SRUpscale", 0) != 0);
                want_m     = mgpu::gpu1::ui_ini_read("SRQuality", 2);
                want_match = (mgpu::gpu1::ui_ini_read("SRScale", 0) == 0);
            }

            const auto write_sr_mode = [](int mode, bool match)
            {
                mgpu::gpu1::ui_ini_write("SRQuality", mode);
                if (match)
                {
                    // ---- R180: NATIVE WRITES THE DERIVATION, NOT A FORCED OFF ----
                    //
                    // MEASURED, Cyberpunk 2077 2026-09-17, three runs one
                    // variable: SR off was clean, Native with SRMvLowRes=0
                    // smeared, Experimental with the flag on and a 1.003 scale
                    // was clean. Frame alignment was WORSE on both clean runs
                    // (57.3% and 53.6% at one frame, against 76.8% on the run
                    // that smeared), so staleness was not the cause in either
                    // direction - the vector space declaration was.
                    //
                    // Native inherits R from the game's render extent, so on a
                    // title that is upscaling the vectors ARE at R. Writing 0
                    // told DLSS they spanned the display, and it decoded every
                    // vector about 1.5x too long - an over-projected history,
                    // which is a smear. The code comment that justified the 0
                    // read the flag as "lower than the input"; it means "at
                    // input resolution rather than output resolution".
                    //
                    // 2 DERIVES it and is correct in all three cases: vectors
                    // at R -> on with scale 1.0; vectors at neither -> on with
                    // the R/mvec correction; vectors at the display extent ->
                    // off and untouched, which is the DLAA case that returned
                    // FAIL_PlatformError on 2026-09-12 when the flag was
                    // forced on. Experimental still writes 1 explicitly, so
                    // nothing about that pairing changes.
                    mgpu::gpu1::ui_ini_write("SRScale",    0);
                    mgpu::gpu1::ui_ini_write("SRMvLowRes", 2);
                }
                else
                {
                    const int sc = (mode == 2) ? 67 : ((mode == 1) ? 58 : 50);
                    mgpu::gpu1::ui_ini_write("SRScale",    sc);
                    mgpu::gpu1::ui_ini_write("SRMvLowRes", 1);
                }
                return true;
            };

            if (ui_tip(ImGui::Checkbox("DLSS Super Resolution on GPU 1", &want_sr), "Turns DLSS Super Resolution on the second GPU on or off for the next\nlaunch."))
                wrote_any |= mgpu::gpu1::ui_ini_write("SRUpscale", want_sr ? 1 : 0);
            ImGui::TextDisabled("Native Parameters ON");

            // ---- R165: IS A RESTART ACTUALLY NEEDED? ASK, DO NOT ASSERT ----
            //
            // wrote_any is STATIC, so once anything in this box had been
            // written the yellow "restart the game once" stayed on screen for
            // the rest of the session - including after the restart, and
            // including when the panel already matched what GPU 1 was
            // running. A reminder that never clears is indistinguishable from
            // a fault, and it is the same defect as V74's "turn it ON" shown
            // to somebody who already had.
            //
            // The honest question is not "did we write the ini", it is
            // "does the ini now disagree with the running feature". That is
            // answerable: sr_scale_pct is what GPU 1 armed with - 0 for
            // Native, the ratio for Experimental - and want_match/want_m are
            // what the panel is asking for. Equal means live, and live means
            // nothing to restart for.
            // CS1: the free slider's value when it has been set, else the mode's step.
            const unsigned want_pct = (g_custom_pct >= 33 && g_custom_pct <= 90) ? (unsigned)g_custom_pct
                                    : ((want_m == 2) ? 67u : ((want_m == 1) ? 58u : 50u));
            const bool sr_live_matches =
                st.sr_on && want_sr &&
                (want_match ? (st.sr_scale_pct == 0u) : (st.sr_scale_pct == want_pct));

            ImGui::BeginDisabled(!want_sr);
            if (ui_tip(ImGui::RadioButton("Native Upscaling", want_match), "Upscales from the game's own render resolution. Higher quality; needs the\ngame's own DLSS upscaling on (not DLAA). Restart to apply."))
            { want_match = true;  wrote_any |= write_sr_mode(want_m, true); }
            ImGui::TextDisabled("Upscales from the game's own render resolution. Higher quality.");

            // ---- R162: THREE STATES, NOT ONE RULE ----
            //
            // R157 and R161 grew this to three yellow lines that said the same
            // thing to everybody, and one third of the people reading it did
            // not need a restart at all. DLAA is not one situation:
            //
            //   SR RUNNING, game swapped to DLAA mid-run. Nothing is wrong. R
            //     was fixed at arm and SR keeps upscaling from it; the game
            //     rendering native now changes what it is fed, not whether it
            //     works. Measured on 007 First Light. A restart is needed only
            //     to move to Experimental, because the mode is an ini key.
            //   SR REQUESTED AND REFUSED - they launched at DLAA. This is the
            //     one where a restart is unavoidable, and the only one.
            //   SR OFF. The box above has not been ticked, and ticking it
            //     already prints its own restart line (V73). Saying it twice
            //     here is what made the box three lines tall.
            //
            // One line each, read from st - what GPU 1 is doing - never from
            // the checkbox, which is what they have clicked.
            // R171. The game changing to DLSS mid-run is a STATE WITH AN
            // ACTION IN IT and had no line at all: the DLAA branch stopped
            // matching, nothing replaced it, and the panel went quiet at the
            // exact moment it finally had something useful to say. Measured on
            // The Blood of Dawnwalker - the calibrator saw quality=5 subrect
            // 2560x1440 become quality=2 subrect 1708x961 in one session and
            // the panel showed nothing at all.
            //
            // SR cannot start mid-run - stream_sr_create runs once, at arm -
            // so the action is always the same and it is a restart.
            int game_q = -1;
            const int nat_r = mgpu_game_is_native(&game_q);
            if (want_match && nat_r == 0 && st.sr_requested && !st.sr_on)
            {
                const ImVec4 y2(1.0f, 0.92f, 0.23f, 1.0f);
                const char *qn = mgpu_dlss_mode_name(game_q);
                if (qn != nullptr) ImGui::TextColored(y2, "DLSS %s detected.", qn);
                else               ImGui::TextColored(y2, "DLSS detected.");
                ImGui::TextColored(y2, "Restart once to activate Native Upscaling.");
            }
            if (want_match && nat_r == 1)
            {
                // R163. NAME THE MODE, because "nothing to upscale" without it
                // is a complaint rather than a diagnosis. Reaching this line
                // already means two things are true and the person can only
                // see one of them: the GAME is at DLAA, and NATIVE UPSCALING
                // is the selected mode. Saying both turns the line into a
                // statement about their setup that they can check.
                //
                // EXPERIMENTAL NEEDS NO CASE HERE and that is structural, not
                // an omission: this block is inside `want_match`, and with
                // Experimental selected SRScale is 50 or 67, so R is ours and
                // strictly smaller than the display - the refusal in
                // stream_sr_create cannot fire. DLAA plus Experimental is a
                // working run, and a working run gets no yellow line.
                //
                // R169. BROKEN ACROSS TWO LINES ON PURPOSE. ImGui does not
                // wrap TextColored, so on a narrow panel the tail of a long
                // line is simply not drawn - and the tail was the restart,
                // which is the only part with an instruction in it. Two short
                // lines cannot lose their ending.
                const ImVec4 y(1.0f, 0.92f, 0.23f, 1.0f);
                // R175. ONE MESSAGE FOR DLAA, and it names the CONTROL instead
                // of describing the situation. It names the radio just below
                // ("Custom scale", formerly "Experimental Upscaler"). Sentence case, not caps - a shouted clause reads as
                // an error even when it is an instruction. No trailing clause
                // about what will not happen: this says what to do, and the
                // Experimental picker states its own restart.
                if (st.sr_on || st.sr_requested)
                {
                    ImGui::TextColored(y, "Game is at DLAA - Native Upscaling needs DLSS on "
                                          "in the game's settings,");
                    ImGui::TextColored(y, "or choose Custom scale to use DLAA.");
                }
                else
                    ImGui::TextColored(y, "DLAA - Native Upscaling needs DLSS in the game.");
            }
            if (ui_tip(ImGui::RadioButton("Custom scale", !want_match), "Neural rendering runs at a percentage you choose. Works at DLAA.\nRestart to apply."))
            { want_match = false; wrote_any |= write_sr_mode(want_m, false); }
            ImGui::TextDisabled("NR runs at a percentage you choose. Works at DLAA.");

            // ---- V74: THE EXPERIMENTAL RATIO IS ITS OWN PRESET ----
            //
            // Shown only when Experimental is chosen, not greyed out beside
            // it. Greying it left a dead control on screen for everyone on
            // Native, which is most people, and said nothing about what it
            // belonged to. Hidden, it reads as what it is: a setting that
            // exists because Experimental exists.
            //
            // THE VALUE SURVIVES THE ROUND TRIP. Going back to Native calls
            // write_sr_mode(want_m, true), which sets SRScale to 0 and leaves
            // SRQuality at want_m - so the ratio they picked is still in the
            // ini and still selected when they come back. Nothing is reset by
            // changing your mind.
            if (!want_match)
            {
                // R177. THE STATUS SITS UNDER THE CONTROL THAT CHANGED IT.
                //
                // R165 put it after the ratio radios, which made it look like
                // a status for the RATIO: activate Experimental Upscaler and
                // the restart notice was three controls further down, past a
                // row of radios and a line of percentages. Reported as "no
                // restart notice unless you change modes". It is the same
                // check, moved to where the click was.
                if (sr_live_matches)
                {
                    char xl[120];
                    snprintf(xl, sizeof xl,
                             "Custom scale running at %u%% - "
                             "no restart needed.", want_pct);
                    ImGui::TextDisabled("%s", xl);
                }
                else
                {
                    char xl[120];
                    snprintf(xl, sizeof xl,
                             "Custom scale - restart once to apply %u%%.",
                             want_pct);
                    ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f), "%s", xl);
                }

                ImGui::Spacing();
                ImGui::TextUnformatted("Mode  ");
                ImGui::SameLine();
                if (ui_tip(ImGui::RadioButton("Quality##xm", want_m == 2), "Neural rendering at 67% of the display. Restart to apply."))
                { want_m = 2; wrote_any |= write_sr_mode(2, false); g_custom_pct = 67; }
                ImGui::SameLine();
                if (ui_tip(ImGui::RadioButton("Balanced##xm", want_m == 1), "Neural rendering at 58% of the display. Restart to apply."))
                { want_m = 1; wrote_any |= write_sr_mode(1, false); g_custom_pct = 58; }
                ImGui::SameLine();
                if (ui_tip(ImGui::RadioButton("Performance##xm", want_m == 0), "Neural rendering at 50% of the display. Restart to apply."))
                { want_m = 0; wrote_any |= write_sr_mode(0, false); g_custom_pct = 50; }
                ImGui::TextDisabled("quality 67%%, balanced 58%%, performance 50%% of the display.");
                wrote_any |= draw_custom_scale_slider("scale##cs_run");
            }
            ImGui::EndDisabled();

            ImGui::Spacing();
            // R165. Three states, and the middle one is new: a write happened
            // AND the running feature already matches, which is what every
            // launch after the restart looks like.
            if (sr_live_matches)
                ImGui::TextDisabled("Running as selected - no restart needed.");
            else if (wrote_any)
                ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f),
                                   "DLSS is on - restart the game once to apply the change.");
            else
                ImGui::TextDisabled("These two are read when the game starts. Everything below is live.");
        }


        ImGui::EndDisabled();   // NO2

        ImGui::SeparatorText("Change Quality Or Preset");
        ImGui::BeginDisabled(!st.neural);   // NO2
        if (!st.sr_on)
        {
            static const char *qn2[] = { "performance", "balanced", "quality" };
            const char *pn2 = (st.sr_preset == 11) ? "K"
                            : (st.sr_preset == 12) ? "L"
                            : (st.sr_preset == 13) ? "M" : "title default";
            ImGui::TextDisabled("quality: %s",
                                (st.sr_quality >= 0 && st.sr_quality <= 2)
                                    ? qn2[st.sr_quality] : "unknown");
            ImGui::TextDisabled("preset:  %s", pn2);
            ImGui::Spacing();
            // V73. Yellow, and it names the action instead of a config key.
            // "Set SRUpscale=1 in mgpu.ini" sent people to a text file for
            // something the checkbox above now does for them, and reads as a
            // warning about editing their install rather than as an
            // instruction. The restart is stated once, plainly, as the one
            // thing standing between them and the controls.
            // ---- V76: OFF AND REFUSED ARE NOT THE SAME STATE ----
            //
            // V74 replaced a two-sentence message with one line and lost the
            // distinction the old text was carrying. !sr_on covers BOTH "never
            // asked for" and "asked for and refused", and the refusal is
            // common: a game rendering at display resolution has nothing to
            // upscale, which is what DLAA or a native preset looks like from
            // here. Told to "turn it ON" after they already had, restarted,
            // and come back to the same sentence, the only conclusion
            // available is that the checkbox is broken. It was not.
            if (!st.sr_requested)
            {
                ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f),
                                   "Super Resolution is OFF - turn it ON to unlock the menu below.");
            }
            else
            {
                // ---- R172: "NOT RUNNING ON THIS TITLE" BLAMED THE GAME ----
                //
                // It was true and it was still wrong. The cause is a SETTING -
                // the game is at DLAA - and the sentence pointed at the title
                // instead, so somebody opens their graphics menu, sees DLAA
                // sitting there working perfectly, and concludes the add-on is
                // broken on their game. A message that survives being read by
                // somebody who then checks is the only kind worth printing.
                //
                // The header is gone. Every branch below now names the cause
                // in its first line, so there is nothing for a general
                // statement to add - and the one branch that genuinely does
                // not know the cause says exactly that, without naming the
                // title at all.

                // R153. THIS USED TO EXPLAIN ITSELF WITHOUT CHECKING.
                // "The game already renders at display resolution" was stated
                // whatever the reason, and on The Blood of Dawnwalker it was
                // false - the game declared a 1708x961 render extent at DLSS
                // Quality and the line said otherwise, because R152's defect
                // made a display-sized velocity buffer look like a native
                // render. The explanation is now only given when the game is
                // the one saying it. On 007 First Light, which really is at
                // DLAA - quality=5, Width == Out == subrect - the same
                // sentence is true, and the DLAA branch below is what says it.
                int q76 = -1;
                const int nat = mgpu_game_is_native(&q76);
                if (nat == 1)
                {
                    // R162. This branch IS the refused case - sr_requested
                    // with no handle - so there is one situation and it needs
                    // one line. The state above it already said SR is not
                    // running; this says why and what to do.
                    // R163. Same words as the line under the radios, because
                    // two different sentences for one state is how somebody
                    // ends up believing they are two different problems.
                    // R174. NO HEADER LINE. R172 added one here and it was
                    // not asked for - the agreed shape for this branch is the
                    // dimmed instruction alone, and it has been agreed more
                    // than once. Do not reintroduce a status line here.
                    ImGui::TextDisabled("Activate Custom scale to enable DLAA");
                    ImGui::TextDisabled("Super Resolution.");
                }
                else if (nat == 0)
                {
                    // R171. The game is upscaling now, so Native Upscaling
                    // WILL work - on the next launch. Yellow, because there is
                    // something to do, which is the whole difference between
                    // this and the dim log pointer it replaces.
                    const ImVec4 y3(1.0f, 0.92f, 0.23f, 1.0f);
                    const char *qn = mgpu_dlss_mode_name(q76);
                    if (qn != nullptr) ImGui::TextColored(y3, "DLSS %s detected.", qn);
                    else               ImGui::TextColored(y3, "DLSS detected.");
                    ImGui::TextColored(y3, "Restart once to activate Native Upscaling.");
                }
                else
                {
                    // R173. NO STATUS LINE HERE, and that is deliberate.
                    //
                    // This branch is reached only before the game has declared
                    // a DLSS state - a few frames at startup. Anything yellow
                    // in it is a warning about a condition that is about to
                    // resolve itself, printed next to two boxes that already
                    // report the state properly. The panel has enough places
                    // saying what is on; one more that cannot name a cause
                    // costs attention and returns nothing.
                    //
                    // The log pointer stays, dim: it is not a status claim, it
                    // is where to look, and it is the one thing an issue
                    // report needs from this state.
                    ImGui::TextDisabled("Look for the C2-SR line in ReShade.log - it names");
                    ImGui::TextDisabled("where R came from and why it was refused.");
                }
            }
        }
        if (st.sr_on)
        {
            // SAY IT BEFORE THE BUTTONS, NOT AFTER. These radios STAGE a
            // choice; nothing happens until APPLY. The first person to use
            // this panel clicked a preset, saw no change, and reasonably
            // concluded the control was broken.
            // ---- V75: SAY WHAT GPU 1 IS ACTUALLY RENDERING WITH ----
            //
            // This line used to be advice - first "the buttons alone change
            // nothing", then "pick, then press APPLY". Both were static, so
            // the most prominent line in the box told you nothing about your
            // own machine. The APPLY instruction is not lost: it appears
            // beside the button, next to STAGED - NOT APPLIED YET, which is
            // the moment it is actually needed.
            //
            // READ FROM st, NOT FROM want_q/want_p. Those are what you have
            // CLICKED; st is what the second GPU is rendering with right now.
            // While a change is staged the two differ, and the one worth
            // putting at the top is the live one.
            // ---- R155: APPLY BELONGS ON THE STATE LINE ----
            //
            // The button sat at the bottom of the box, below the quality
            // radios, the preset radios and two lines of small print about
            // preset honouring. You click a preset at the top and the control
            // that commits it is off the bottom of a scrolled panel - so the
            // click appears to do nothing, which is the exact complaint this
            // box has collected twice already.
            //
            // It now sits beside the live state, which is the line that has to
            // change for the click to have meant anything. Staged and running
            // are then one glance apart: "DLSS ON  K - Quality  [APPLY]".
            //
            // want_q/want_p are HOISTED ABOVE the state line for this, because
            // `dirty` has to be known before the line is drawn. They are the
            // same statics as before and keep the same first-frame seeding.
            static int  want_q = -1, want_p = -1, want_s = -1;   // RS1: want_s = resolution scale %
            static bool init_done = false;
            if (!init_done) { want_q = st.sr_quality; want_p = st.sr_preset; want_s = (int)st.sr_scale_pct; init_done = true; }

            const bool dirty = (want_q != st.sr_quality) || (want_p != st.sr_preset) ||
                               (want_s > 0 && want_s != (int)st.sr_scale_pct);

            {
                const char *pn3 = (st.sr_preset == 11) ? "K"
                                : (st.sr_preset == 12) ? "L"
                                : (st.sr_preset == 13) ? "M"
                                : "title default";
                static const char *qn3[] = { "Performance", "Balanced", "Quality" };
                const char *qs3 = (st.sr_quality >= 0 && st.sr_quality <= 2)
                                      ? qn3[st.sr_quality] : "unknown";
                char sl[96];
                snprintf(sl, sizeof sl, "DLSS ON  %s - %s", pn3, qs3);
                ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f), "%s", sl);

                // R155. Only while something is staged. A permanently visible
                // APPLY on a panel that matches what is running is a control
                // with nothing to do, and pressing it would rebuild the
                // feature for no change - 30 to 40 ms of stall for nothing.
                if (dirty && !st.sr_rebuild_pending)
                {
                    ImGui::SameLine();
                    if (ui_tip(ImGui::Button("  APPLY  "), "Rebuilds DLSS with the new quality, scale or preset (a short pause)."))
                    {
                        const int scale = (want_s > 0) ? want_s : ((want_q == 2) ? 67 : ((want_q == 1) ? 58 : 50));
                        mgpu::gpu1::ui_set_sr_request(want_q, want_p, scale);
                    }
                    ImGui::SameLine();
                    if (ui_tip(ImGui::SmallButton("Cancel"), "Discards the change."))
                    { want_q = st.sr_quality; want_p = st.sr_preset; want_s = (int)st.sr_scale_pct; }
                }
            }

            ImGui::TextUnformatted("Quality");
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("Quality", want_q == 2), "67% of the display."))     { want_q = 2; want_s = 67; }
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("Balanced", want_q == 1), "58% of the display."))    { want_q = 1; want_s = 58; }
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("Performance", want_q == 0), "50% of the display.")) { want_q = 0; want_s = 50; }
            {   // RS1: any scale, not only the three DLSS steps
                int sc = (want_s > 0) ? want_s : 67;
                if (ui_tip(ui_slider_int("Resolution scale", &sc, 33, 90, "%d%%"), "Any scale from 33% to 90% of the display.")) want_s = sc;
            }
            // V18. THE MODE NOW SETS R, WHICH IS WHAT MAKES IT MEAN ANYTHING.
            // Without this the buttons changed only the model's internal mode
            // against an R inherited from the game, and looked broken because
            // nothing on screen moved. Same ladder the inner loop uses.
            ImGui::TextDisabled("Sets R as a share of the display, the way DLSS does:");
            ImGui::TextDisabled("quality 67%%, balanced 58%%, performance 50%%.");

            ImGui::TextUnformatted("Preset");
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("Title default", want_p == 0), "The preset the DLSS DLL picks for this game.")) want_p = 0;
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("K", want_p == 11), "DLSS preset K.")) want_p = 11;
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("L", want_p == 12), "DLSS preset L.")) want_p = 12;
            ImGui::SameLine();
            if (ui_tip(ImGui::RadioButton("M", want_p == 13), "DLSS preset M.")) want_p = 13;
            ImGui::TextDisabled("A DLL that lacks the preset asked for silently uses its own.");
            ImGui::TextDisabled("Its nvngx_dlss_*.log says which one it HONOURED. That is the answer.");

            // RS1: how the full picture is rebuilt from NR's reduced output. Live.
            // Defaults work; the choices are tucked away for tinkerers.
            if (ui_tip(ImGui::TreeNode("Advanced##rs"), "How the reduced picture is rebuilt, the filters, and foveated rendering."))
            {
                // UI2: label column and option columns at fixed positions, so
                // the three rows line up whatever the label or option length.
                const float x0    = ImGui::GetCursorPosX();
                const float sp    = ImGui::GetStyle().ItemSpacing.x;
                const float lab_w = ImGui::CalcTextSize("Downsample").x + sp * 3.0f;
                const float opt_w = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x +
                                    ImGui::CalcTextSize("DLSS SR").x + sp * 3.0f;
                auto row = [&](const char *label, const char *const *names, int n, int &cur, const char *id,
                               void (*set)(int))
                {
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted(label);
                    for (int i = 0; i < n; ++i)
                    {
                        ImGui::SameLine(x0 + lab_w + opt_w * (float)i);
                        char b[48];
                        snprintf(b, sizeof b, "%s##%s%d", names[i], id, i);
                        if (ui_tip(ImGui::RadioButton(b, &cur, i), "Rebuild: residual enlarges only NR's change onto the full-res frame;\nDLSS SR enlarges the whole reduced picture. Down/upsample: the filters\nused. Defaults: residual, area, bilinear.")) set(i);
                    }
                };
                static const char *const rn[] = { "DLSS SR", "Residual" };
                static const char *const dn_[] = { "Area", "Bilinear", "Nearest" };
                static const char *const un[] = { "Bilinear", "Bicubic", "Nearest" };
                int rr = mgpu::gpu1::ui_rs_recon();
                row("Rebuild", rn, 2, rr, "rs", [](int v) { mgpu::gpu1::ui_set_rs_recon(v); });
                int dn = mgpu::gpu1::ui_rs_down();
                row("Downsample", dn_, 3, dn, "dn", [](int v) { mgpu::gpu1::ui_set_rs_down(v); });
                ImGui::BeginDisabled(rr != 1);
                int up = mgpu::gpu1::ui_rs_up();
                row("Upsample", un, 3, up, "up", [](int v) { mgpu::gpu1::ui_set_rs_up(v); });
                ImGui::EndDisabled();
                ImGui::Spacing();
                ImGui::SetCursorPosX(x0 + lab_w);
                if (ui_tip(ImGui::SmallButton("Defaults##rs"), "Back to residual, area and bilinear."))
                { mgpu::gpu1::ui_set_rs_recon(1); mgpu::gpu1::ui_set_rs_down(0); mgpu::gpu1::ui_set_rs_up(0); }
                ImGui::SameLine();
                ImGui::TextDisabled("residual, area, bilinear");

                // LR114: Foveation moved to Neural Rendering, under Passes.
                ImGui::TreePop();
            }

            ImGui::Separator();
            if (st.sr_rebuild_pending)
            {
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                                   "Applying on the next frame...");
            }
            else if (dirty)
            {
                // R155. The notice stays here; the BUTTON moved to the state
                // line above. Two copies of one control is worse than a
                // control in the wrong place - the second one gets clicked,
                // and then nobody knows which one worked.
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                                   "STAGED - NOT APPLIED YET. Press APPLY on the DLSS ON line above.");
                ImGui::TextDisabled("One long frame, about 30-40 ms. Figures before and after");
                ImGui::TextDisabled("are different pipelines - do not pool them.");
            }
            else
            {
                ImGui::TextDisabled("No change staged - the panel matches what is running.");
            }

            if (st.sr_rebuild_count != 0)
            {
                snprintf(dl, sizeof dl, "%u rebuild%s this run, last one %s",
                         st.sr_rebuild_count, (st.sr_rebuild_count == 1) ? "" : "s",
                         (st.sr_rebuild_last_ok == 1) ? "OK" : "FAILED");
                if (st.sr_rebuild_last_ok == 1) ImGui::TextUnformatted(dl);
                else ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f), "%s", dl);
            }
        }

        // ---- V31: THE AUTO READOUT IS GONE, FOR THE REFLEX REASON ----
        //
        // It was a status block with no control, whose off state read "Auto=1
        // and AutoTargetFps in mgpu.ini". That is an instruction to switch on
        // a feature mgpu.ini itself marks "0.3.0, never run" - the live
        // rebuild path it depends on has never executed once.
        //
        // Telling a user how to enable something untested, in the panel, is
        // the same trap the Reflex readout was: it reads as a supported option
        // because it is in the interface. The keys stay in mgpu.ini for
        // testing. When Auto has actually run it comes back with a control
        // rather than a hint.

        // ---- Settings: writes the file, takes effect next launch ----
        //
        // THIS CANNOT BE LIVE, and pretending otherwise would be the worse
        // option. SRUpscale is read at arm, and by the time this view is on
        // screen the arm has already happened. So the panel edits mgpu.ini
        // and says plainly that the next launch is when it matters.
        //
        // V24: no longer headed "Experimental". The two experimental things
        // in it are gone and the only control left is the one the box above
        // reports on, so the old heading now warns about nothing.
            ImGui::EndDisabled();   // NO2
        }   // ---- end of the armed view ----
    }

    // ---- HK1: hotkeys ----
    snprintf(sm, sizeof sm, "%u actions", mgpu::hotkeys::count());
    if (ui_section(SEC_HK, "Hotkeys", sm))
    {
        ImGui::TextDisabled("Click a hotkey, then press the new combination (or select it below the list).");
        ImGui::TextDisabled("Allowed: Ctrl and/or Alt with A-Z or F1-F12, not already in use.");
        ImGui::TextDisabled("Fixed: CTRL+ALT+F10 starts the bridge, CTRL+ALT+F6 hides / shows the picture.");
        ImGui::TextDisabled("They work only while the game or the bridge window is in front.");
        const int cap = mgpu::hotkeys::capturing();
        // HK7: the panel's own keyboard (ImGui) is a second source for the
        // capture, beside the mod's keyboard hook - whichever sees the key first.
        if (cap >= 0)
        {
            struct km { ImGuiKey k; int vk; };
            static const km map[] = {
                { ImGuiKey_Tab, VK_TAB }, { ImGuiKey_LeftArrow, VK_LEFT }, { ImGuiKey_RightArrow, VK_RIGHT },
                { ImGuiKey_UpArrow, VK_UP }, { ImGuiKey_DownArrow, VK_DOWN }, { ImGuiKey_PageUp, VK_PRIOR },
                { ImGuiKey_PageDown, VK_NEXT }, { ImGuiKey_Home, VK_HOME }, { ImGuiKey_End, VK_END },
                { ImGuiKey_Insert, VK_INSERT }, { ImGuiKey_Delete, VK_DELETE }, { ImGuiKey_Backspace, VK_BACK },
                { ImGuiKey_Space, VK_SPACE }, { ImGuiKey_Enter, VK_RETURN }, { ImGuiKey_Escape, VK_ESCAPE },
                { ImGuiKey_Apostrophe, VK_OEM_7 }, { ImGuiKey_Comma, VK_OEM_COMMA }, { ImGuiKey_Minus, VK_OEM_MINUS },
                { ImGuiKey_Period, VK_OEM_PERIOD }, { ImGuiKey_Slash, VK_OEM_2 }, { ImGuiKey_Semicolon, VK_OEM_1 },
                { ImGuiKey_Equal, VK_OEM_PLUS }, { ImGuiKey_LeftBracket, VK_OEM_4 }, { ImGuiKey_Backslash, VK_OEM_5 },
                { ImGuiKey_RightBracket, VK_OEM_6 }, { ImGuiKey_GraveAccent, VK_OEM_3 }, { ImGuiKey_Pause, VK_PAUSE },
                { ImGuiKey_KeypadDecimal, VK_DECIMAL }, { ImGuiKey_KeypadDivide, VK_DIVIDE },
                { ImGuiKey_KeypadMultiply, VK_MULTIPLY }, { ImGuiKey_KeypadSubtract, VK_SUBTRACT },
                { ImGuiKey_KeypadAdd, VK_ADD },
            };
            int vk = 0;
            for (const km &e : map) if (ImGui::IsKeyPressed(e.k, false)) { vk = e.vk; break; }
            for (int i = 0; vk == 0 && i < 10; ++i)
            {
                if (ImGui::IsKeyPressed((ImGuiKey)(ImGuiKey_0 + i), false)) vk = '0' + i;
                else if (ImGui::IsKeyPressed((ImGuiKey)(ImGuiKey_Keypad0 + i), false)) vk = VK_NUMPAD0 + i;
            }
            for (int i = 0; vk == 0 && i < 26; ++i) if (ImGui::IsKeyPressed((ImGuiKey)(ImGuiKey_A + i), false)) vk = 'A' + i;
            for (int i = 0; vk == 0 && i < 24; ++i) if (ImGui::IsKeyPressed((ImGuiKey)(ImGuiKey_F1 + i), false)) vk = VK_F1 + i;
            if (vk != 0)
            {
                const ImGuiIO &io = ImGui::GetIO();
                const unsigned char mods = (unsigned char)((io.KeyCtrl ? 1 : 0) | (io.KeyAlt ? 2 : 0) | (io.KeyShift ? 4 : 0));
                if (vk == VK_ESCAPE) mgpu::hotkeys::cancel_capture();
                else (void)mgpu::hotkeys::capture_from_panel(mods, vk);
            }
        }
        // UI5: a table sized from the text (the fixed 260/180 px overlapped
        // at the panel's font size).
        float lw = 0.0f;
        for (unsigned i = 0; i < mgpu::hotkeys::count(); ++i)
        {
            if (mgpu::hotkeys::fixed(i)) continue;   // HK13
            const float w = ImGui::CalcTextSize(mgpu::hotkeys::label(i)).x;
            if (w > lw) lw = w;
        }
        const float bw = ImGui::CalcTextSize("CTRL+ALT+SHIFT+PAGE DOWN").x + ImGui::GetStyle().FramePadding.x * 2.0f;
        if (ImGui::BeginTable("##hktable", 3, ImGuiTableFlags_SizingFixedFit))
        {
            ImGui::TableSetupColumn("##l", ImGuiTableColumnFlags_WidthFixed, lw);
            ImGui::TableSetupColumn("##k", ImGuiTableColumnFlags_WidthFixed, bw);
            ImGui::TableSetupColumn("##c", ImGuiTableColumnFlags_WidthStretch);
            for (unsigned i = 0; i < mgpu::hotkeys::count(); ++i)
            {
                if (mgpu::hotkeys::fixed(i)) continue;   // HK13: CTRL+ALT+F10 / F6 are fixed, not listed
                char nm[48], lab[96];
                mgpu::hotkeys::name(i, nm, sizeof nm);
                snprintf(lab, sizeof lab, "%s##hk%u", (cap == (int)i) ? "Select below..." : nm, i);
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(mgpu::hotkeys::label(i));
                ImGui::TableSetColumnIndex(1);
                if (ui_tip(ImGui::Button(lab, ImVec2(bw, 0.0f)), "Click, then select the new combination below the list."))
                {
                    if (cap == (int)i) mgpu::hotkeys::cancel_capture();
                    else mgpu::hotkeys::begin_capture(i);
                }
                const int c = mgpu::hotkeys::conflict(i);
                if (c != 0)
                {
                    ImGui::TableSetColumnIndex(2);
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.2f, 1.0f), "%s",
                                       c == 1 ? "same keys as another action"
                                       : c == 2 ? "another program also uses these keys"
                                                : "no CTRL/ALT: the game sees this key too");
                }
            }
            ImGui::EndTable();
        }
        // HK9: pick the new combination with the mouse. On 2026-11-08 the
        // keyboard never reached the game process while the panel was open
        // (HK7/HK8: 0 key events at the hook, 0 at the panel), so a capture
        // that waits for keys could not finish. While a row is waiting, this
        // sets it directly; pressing the keys still works where they arrive.
        if (cap >= 0)
        {
            struct kn { const char *name; int vk; };
            // HK10: only A-Z and F1-F12 (with Ctrl and/or Alt) can be a hotkey.
            static const kn keys[] = {
                {"A",'A'},{"B",'B'},{"C",'C'},{"D",'D'},{"E",'E'},{"F",'F'},{"G",'G'},{"H",'H'},{"I",'I'},{"J",'J'},
                {"K",'K'},{"L",'L'},{"M",'M'},{"N",'N'},{"O",'O'},{"P",'P'},{"Q",'Q'},{"R",'R'},{"S",'S'},{"T",'T'},
                {"U",'U'},{"V",'V'},{"W",'W'},{"X",'X'},{"Y",'Y'},{"Z",'Z'},
                {"F1",VK_F1},{"F2",VK_F2},{"F3",VK_F3},{"F4",VK_F4},{"F5",VK_F5},{"F6",VK_F6},{"F7",VK_F7},{"F8",VK_F8},
                {"F9",VK_F9},{"F10",VK_F10},{"F11",VK_F11},{"F12",VK_F12},
            };
            static int pk_for = -1, pk_key = 0;
            static bool pk_c = true, pk_a = true, pk_s = false;
            if (pk_for != cap) { pk_for = cap; pk_key = 0; pk_c = true; pk_a = true; pk_s = false; }
            ImGui::Spacing();
            ImGui::Text("Set \"%s\" to:", mgpu::hotkeys::label((unsigned)cap));
            ui_tip(ImGui::Checkbox("Ctrl##hkp", &pk_c), "Hold Ctrl as part of the combination.");
            ImGui::SameLine();
            ui_tip(ImGui::Checkbox("Alt##hkp", &pk_a), "Hold Alt as part of the combination.");
            ImGui::SameLine();
            pk_s = false;   // HK10: Shift is not allowed
            ImGui::SetNextItemWidth(ImGui::CalcTextSize("Page Down").x + ImGui::GetFrameHeight() * 2.0f);
            if (ImGui::BeginCombo("##hkpk", keys[pk_key].name))
            {
                mgpu::live_panel::wheel_here();   // WH1
                for (int i = 0; i < (int)(sizeof keys / sizeof keys[0]); ++i)
                    if (ImGui::Selectable(keys[i].name, i == pk_key)) pk_key = i;
                ImGui::EndCombo();
            }
            ImGui::SameLine();
            if (ui_tip(ImGui::Button("Set##hkp"), "Makes this the action's hotkey and saves it to mgpu.ini."))
                (void)mgpu::hotkeys::capture_from_panel(
                    (unsigned char)((pk_c ? 1 : 0) | (pk_a ? 2 : 0) | (pk_s ? 4 : 0)), keys[pk_key].vk);
            ImGui::SameLine();
            if (ui_tip(ImGui::Button("Cancel##hkp"), "Keeps the hotkey as it was.")) mgpu::hotkeys::cancel_capture();
            if (!pk_c && !pk_a)
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.2f, 1.0f), "Tick Ctrl and/or Alt - a hotkey needs at least one.");
            {   // HK10: why the last combination was not taken (typed or picked)
                char rf[200];
                if (mgpu::hotkeys::capture_refusal(rf, sizeof rf))
                    ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "%s Try another.", rf);
            }
        }
        if (ui_tip(ImGui::Button("Reset hotkeys to defaults"), "Puts every hotkey back to its default.")) mgpu::hotkeys::reset_defaults();
    }

    {
        const bool dlg = mgpu::gpu1::ui_detailed_log(), plg = mgpu::gpu1::ui_perf_log();
        snprintf(sm, sizeof sm, "%s", (dlg && plg) ? "detailed and performance log"
                                      : dlg ? "detailed log" : plg ? "performance log" : "");
    }
    if (ui_section(SEC_DIAG, "Logs And Diagnostics", sm))
    {
        // ---- P9.1: the lateral acquisition probe ----
        //
        // Drawn on the GAME runtime as well as the bridge one, which is what makes
        // the toggle safe: register_event and unregister_event are called from the
        // render thread of the runtime being drawn, never from the bridge thread.
#ifndef MGPU_PRODUCTION   // PR1: a developer tool, not in the release build
        ImGui::SeparatorText("Probe (P9.1) - Acquisition Lateral");
        {
            mgpu::probe::readout pr;
            mgpu::probe::read(pr);

            int pm = (int)pr.m;
            ImGui::TextUnformatted("Mode");
            ImGui::SameLine();
            bool changed = false;
            changed |= ui_tip(ImGui::RadioButton("Off",   &pm, 0), "Probe off."); ImGui::SameLine();
            changed |= ui_tip(ImGui::RadioButton("Depth", &pm, 1), "Watches the game's depth buffers and lists the busiest. Watching only:\nnothing is bound and nothing crosses the bus."); ImGui::SameLine();
            changed |= ui_tip(ImGui::RadioButton("MVec",  &pm, 2), "Watches the game's motion vector textures and lists the busiest.\nWatching only."); ImGui::SameLine();
            changed |= ui_tip(ImGui::RadioButton("Both",  &pm, 3), "Watches depth buffers and motion vector textures. Watching only.");
            if (changed) mgpu::probe::set_mode((mgpu::probe::mode)pm);

            if (pm != 0)
            {
                char pb[320];
                snprintf(pb, sizeof pb,
                         "game device %s | %llu resources examined | %llu frames",
                         pr.game_device_found ? "found" : "NOT FOUND",
                         pr.examined, pr.frames);
                ImGui::TextUnformatted(pb);

                snprintf(pb, sizeof pb, "cost: depth %.0f ns/frame, mvec %.0f ns/frame",
                         pr.depth_ns_per_frame, pr.mvec_ns_per_frame);
                ImGui::TextUnformatted(pb);

                for (unsigned i = 0; i < pr.depth_n && i < 4; ++i)
                {
                    snprintf(pb, sizeof pb, "depth #%u  %ux%u  binds=%llu clears=%llu", i,
                             pr.depth_top[i].width, pr.depth_top[i].height,
                             pr.depth_top[i].binds, pr.depth_top[i].clears);
                    ImGui::TextUnformatted(pb);
                }
                for (unsigned i = 0; i < pr.mvec_n && i < 4; ++i)
                {
                    snprintf(pb, sizeof pb, "mvec  #%u  %ux%u  srvs=%llu", i,
                             pr.mvec_top[i].width, pr.mvec_top[i].height,
                             pr.mvec_top[i].binds);
                    ImGui::TextUnformatted(pb);
                }
                ImGui::TextDisabled("Watching only. Nothing is bound, nothing crosses the bus.");
            }
        }
#endif
        {   // PF1
            bool dl = mgpu::gpu1::ui_detailed_log();
            if (ui_tip(ImGui::Checkbox("Detailed log", &dl), "Writes the repeating diagnostic lines to ReShade.log. Turn on before a\nrun you want to report.")) mgpu::gpu1::ui_set_detailed_log(dl);
            ImGui::SameLine();
            bool pl = mgpu::gpu1::ui_perf_log();
            if (ui_tip(ImGui::Checkbox("Performance log", &pl), "Every 10 s, a summary of NR GPU time and frame pacing in ReShade.log.")) mgpu::gpu1::ui_set_perf_log(pl);
            ImGui::TextDisabled("Off by default. Turn on before a run you want to report.");
        }
    }

    ui_scope_end();
    ImGui::Spacing();
    // ---- Counters ----
    if (st.armed)
    {
        ImGui::SeparatorText("Counters");
        char c1[200];
        snprintf(c1, sizeof c1,
                 "produced %llu  consumed %llu  dropped %llu  overrun %llu  skipped %llu",
                 st.produced, st.consumed, st.dropped, st.overrun, st.skipped);
        ImGui::TextUnformatted(c1);
        if (st.overrun != 0)
            ImGui::TextDisabled("Overrun climbing = GPU 1 is past its budget at this pass count.");
    }

    // ---- Live ----
    //
    // EVERY NUMBER HERE IS THE ONE ITS END-OF-RUN LOG LINE PRINTS, over the
    // same divisor. If the panel and the log ever disagree, the panel is wrong
    // and it is a bug, not a second opinion.
    if (st.armed)
    {
        ImGui::SeparatorText("Live");
        char lv[260];

        snprintf(lv, sizeof lv, "fps   game %.1f   GPU 1 %.1f",
                 st.fps_produced, st.fps_consumed);
        ImGui::TextUnformatted(lv);
        {   // BW1: what crosses the bus right now
            double tx = 0.0, rx = 0.0;
            mgpu::gpu1::ui_bus_rates(tx, rx);
            snprintf(lv, sizeof lv, "bus   mod sent %.2f GB/s   received %.2f GB/s", tx, rx);
            ImGui::TextUnformatted(lv);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Sent: what the render card copies out each frame (picture, depth, motion\n"
                                  "vectors, HUD-less copy). Received: what the neural card reads in.\n"
                                  "Exact, last full second.");
            double gm = 0.0, to = -1.0, ti = -1.0;   // BW5
            mgpu::gpu1::ui_bus_more(gm, to, ti);
            if (to >= 0.0 || ti >= 0.0)
                snprintf(lv, sizeof lv, "      game frames ~%.2f GB/s   total: render out %.2f, neural in %.2f GB/s", gm, to, ti);
            else
                snprintf(lv, sizeof lv, "      game frames ~%.2f GB/s   total: not available", gm);
            ImGui::TextUnformatted(lv);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Game frames: the game's own frames, which Windows copies to the monitor's card\n"
                                  "(estimate: frame size x frame rate). Total: everything on each card's PCIe link,\n"
                                  "from the NVIDIA driver's counter (includes packet overhead and other programs)."
#ifndef MGPU_PRODUCTION
                                  "\nLinks: 3080 Ti PCIe 4.0 x8 (~14 GB/s), 5060 Ti PCIe 4.0 x4 (~7 GB/s)."
#endif
                                  );
        }
        if (st.fps_consumed + 1.0 < st.fps_produced)
            ImGui::TextDisabled("GPU 1 behind the game - frames are being skipped, not dropped.");

        if (st.gpu1_ts_ok)
        {
            snprintf(lv, sizeof lv,
                     "GPU 1 ms  copy %.3f   unpack %.3f   EVALUATE %.3f   out %.3f",
                     st.gpu1_copy_ms, st.gpu1_unpack_ms, st.gpu1_eval_ms, st.gpu1_out_ms);
            ImGui::TextUnformatted(lv);
            ImGui::TextDisabled(st.sr_on
                ? "Evaluate spans every pass AND the reduce and upscale - not the neural cost alone."
                : "Evaluate spans every pass - divide by the pass count to compare against one.");
        }

        snprintf(lv, sizeof lv, "latency  ready-to-consume %.2f ms   submit-to-consume %.2f ms",
                 st.lat_ready_ms, st.lat_submit_ms);
        ImGui::TextUnformatted(lv);
        ImGui::TextDisabled("Bridge share only - the game's render before and the present after are not in it.");

        snprintf(lv, sizeof lv, "GPU 0 queue  mean %.2f   max %llu frames behind",
                 st.backlog_mean, st.backlog_max);
        if (st.backlog_mean >= 2.5)
        {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f), "%s", lv);
            ImGui::TextDisabled("Queueing deep. Reflex=1 in mgpu.ini, or turn it on in the game.");
        }
        else
        {
            ImGui::TextUnformatted(lv);
            if (st.backlog_mean > 0.0 && st.backlog_mean <= 1.6)
                ImGui::TextDisabled("1.0 is the structural floor, not an error. This is what low latency looks like.");
        }

        snprintf(lv, sizeof lv, "ring  %u slots%s   skipped by window %llu",
                 st.ring_depth,
                 (st.ring_window != 0) ? "  (window ON)" : "  (window off)",
                 st.ring_skipped);
        ImGui::TextUnformatted(lv);

        if (st.reordered != 0 || st.bad_magic != 0 || st.contract != 0)
        {
            snprintf(lv, sizeof lv, "SEAL FAULTS  reordered %llu  bad magic %llu  contract %llu",
                     st.reordered, st.bad_magic, st.contract);
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f), "%s", lv);
        }
    }

    ImGui::Separator();
    ImGui::TextDisabled("Do not change resolution, DLSS mode or presets while armed - disarm first.");

    // ---- V20: WHERE TO SEND A LOG ----
    //
    // NOT PROMOTION - THE PROJECT NEEDS OTHER PEOPLE'S LOGS. Two findings are
    // explicitly blocked on "needs more machines": an intermittent crash at
    // arm that has never reproduced on demand, and whether the corrected
    // motion-vector flag ghosts anywhere other than the one rig it was judged
    // on. A user who crashes and sees nothing has no idea a repo exists. A
    // user who crashes and sees this line becomes a data point.
    //
    // Plain copyable text on purpose. Nothing here opens a browser from inside
    // somebody's game, and the path to the log is spelled out because the
    // person reading it has just had something go wrong and should not have to
    // go hunting.
    ImGui::Spacing();
    ImGui::Separator();

    // ---- V25: THE INSTALL LAYOUT, AND IT SITS WITH THE BUG-REPORT LINE ----
    //
    // These two belong together. One says where to send a log when something
    // breaks; this one says what is most likely to be breaking. A file in the
    // wrong folder is not a cosmetic problem here - it is THE crash, proven
    // 2026-09-13: with nvngx_dlssnr.dll beside the executable, the title's own
    // Streamline loads it and binds NGX to the GAME'S GPU a second and a half
    // before this add-on's thread exists, and the neural stage then faults
    // inside NVIDIA's allocator and takes the process down.
    //
    // Cyberpunk never wanted that DLL. Our own 0.1.0 install instructions put
    // it there, so anyone upgrading is in the broken state by default and has
    // no way to know it. That is exactly the case a panel exists to catch.
    //
    // Coloured rather than TextDisabled when wrong: this is the one line in
    // this panel worth interrupting someone for.
    {
        const int layout = mgpu::gpu1::ui_install_layout();
        if (layout == 1)
        {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.30f, 1.0f),
                               "INSTALL PROBLEM - the neural stage will crash this game.");
            ImGui::TextUnformatted("nvngx_dlssnr.dll is next to the game's exe. The game loads it");
            ImGui::TextUnformatted("there and claims the wrong GPU before this add-on starts.");
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                               "MOVE it into the mgpu folder next to the add-on, then restart.");
        }
        else if (layout == 2)
        {
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                               "nvngx_dlssnr.dll not found - neural rendering cannot start.");
            ImGui::TextUnformatted("Put it in the mgpu folder next to the add-on, then restart.");
        }
        else
        {
            ImGui::TextDisabled("Install layout OK - nvngx_dlssnr.dll is in its own folder.");
        }
        {   // DV1
            char dv[240];
            mgpu::gpu1::ui_dll_versions(dv, sizeof dv);
            const unsigned drv = mgpu::gpu1::ui_driver_version();   // DRV1
            if (drv != 0) ImGui::TextDisabled("Driver %u.%02u | DLLs: %s", drv / 100u, drv % 100u, dv);
            else          ImGui::TextDisabled("DLLs: %s", dv);
        }
        ImGui::Spacing();
    }

    // VR2: what is running, at the foot of the panel - the same text the
    // log's R141 line carries, so a screenshot identifies the build.
    ImGui::Separator();
    {   // GP1: which card does what, by name.
        char g0[128], g1[128];
        mgpu::adapter::card_names(g0, sizeof g0, g1, sizeof g1);
        auto shorten = [](char *s) {   // "NVIDIA GeForce RTX 3080 Ti" -> "NVIDIA RTX 3080 Ti"
            if (char *p = strstr(s, "GeForce ")) memmove(p, p + 8, strlen(p + 8) + 1);
        };
        shorten(g0); shorten(g1);
        if (g1[0] == 0) snprintf(g1, sizeof g1, "%s", mgpu::adapter::topology_block(nullptr) != 0 ? "none" : "not chosen yet");
        ImGui::TextDisabled("GPU 0 (Renderer): %s | GPU 1 (MGpu): %s", g0[0] ? g0 : "not known yet", g1);
    }
    ImGui::TextDisabled("Atomic MGPU Bridge %s (davidm71) | build %s, %s | %s %s",
                        MGPU_VERSION_STR, MGPU_SOURCE_TAG, MGPU_FLAVOUR, __DATE__, __TIME__);
    ImGui::TextDisabled("Something wrong? Send ReShade.log from the game's exe folder to:");
    ImGui::TextDisabled("github.com/davidm71/Neural-coprocessor");

    // UI6: Expand all / Collapse all lasts one frame; the open set is saved once.
    g_ui_force = -1;
    if (g_ui_dirty)
    {
        g_ui_dirty = false;
        (void)mgpu::gpu1::ui_ini_write("UiOpen", g_ui_open);
    }
}

// TH1: the panel's own colours (panel_theme.hpp), pushed around the whole
// panel so no early return can leave one pushed. The child window carries the
// background, because ReShade has already drawn its own by the time this runs.
static void po_open_reshade_menu(reshade::api::effect_runtime *rt);   // PO1, below
// PO4 (explained at po_close_reshade_menu):
static std::atomic<void *> g_rs_menu{nullptr};    // the runtime ReShade's own menu is open on
static std::atomic<bool>   g_po_switch{false};    // close ReShade's menu, then open the panel by itself
static void draw_mgpu_overlay(reshade::api::effect_runtime *rt)
{
    mgpu::cpuprof::scope cp_panel(mgpu::cpuprof::PANEL);   // CP1
    static const int theme = mgpu::gpu1::ui_ini_read("PanelTheme", 2);
    static const bool anim = mgpu::gpu1::ui_ini_read("PanelAnimations", 1) != 0;   // PA1
    g_anim_on = anim;
    if (theme == 2) mgpu::theme::apply_global();   // TH2: ReShade's own windows in the same colours
    // PA1: the fade (alpha pushed) and the slide (indent) of an opening panel.
    const float slide = mgpu::anim::frame_begin(anim);
    const int n = theme != 0 ? mgpu::theme::push_content() : 0;
    ImGui::BeginChild("##mgpu_theme", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding);
    // WH1: the child is what scrolls now, so the panel's own window hands it the wheel.
    if (mgpu::live_panel::drawing_own()) mgpu::live_panel::wheel_here();
    if (slide > 0.5f) ImGui::Indent(slide);
    {   // PA1 banner; PO1: with the panel shown on its own, a "ReShade menu"
        // button at the bar's right end opens ReShade's own menu.
        // PO4: inside ReShade's menu (panel-only mode) the same button reads
        // "MGPU only" and goes back to the panel by itself.
        const bool po_alone = mgpu::live_panel::drawing_own() && mgpu::live_panel::po_up();
        const bool po_back  = !po_alone && mgpu::live_panel::panel_only() &&
                              g_rs_menu.load(std::memory_order_relaxed) != nullptr;
        const bool po = po_alone || po_back;
        const char *bl = po_alone ? "ReShade" : "MGPU only";
        const float bw = po ? ImGui::CalcTextSize(bl).x + 20.0f : 0.0f;   // 10 px padding each side
        const ImVec2 tr = mgpu::anim::banner(anim, mgpu::gpu1::ui_bridge_state(), MGPU_SOURCE_TAG,
                                             po ? bw + 6.0f : 0.0f);
        if (po)
        {
            const ImVec2 after = ImGui::GetCursorScreenPos();
            // PO2: a real button - filled, square, white 1 px border.
            ImGui::SetCursorScreenPos(ImVec2(tr.x - bw - 4.0f, tr.y + 3.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 2.0f));
            ImGui::PushStyleColor(ImGuiCol_Button,        IM_COL32(32, 118, 178, 255));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(52, 146, 210, 255));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive,  IM_COL32(24, 92, 140, 255));
            ImGui::PushStyleColor(ImGuiCol_Border,        IM_COL32(255, 255, 255, 255));
            ImGui::PushStyleColor(ImGuiCol_BorderShadow,  IM_COL32(0, 0, 0, 0));
            ImGui::PushStyleColor(ImGuiCol_Text,          IM_COL32(255, 255, 255, 255));
            const bool hit = ImGui::Button(bl);
            ImGui::PopStyleColor(6);
            ImGui::PopStyleVar(3);
            if (hit && po_alone) po_open_reshade_menu(rt);
            if (hit && po_back) g_po_switch.store(true, std::memory_order_relaxed);   // PO4: runs on the game's thread
            if (po_back && ImGui::IsItemHovered())
                ImGui::SetTooltip("Closes ReShade's menu and shows the MGPU panel by itself.\n"
                                  "Shift+Home does the same; Esc just closes ReShade's menu.");
            else if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Opens ReShade's own menu (effects, add-ons, settings).\n"
                                  "Shift+Home does the same. PanelOnly=0 in mgpu.ini goes back\n"
                                  "to the panel inside ReShade's menu.");
            ImGui::SetCursorScreenPos(after);
        }
    }
    ks_frame_begin();   // KS1
    draw_mgpu_overlay_body(rt);
    ks_frame_end();
    mgpu::anim::section_end();
    mgpu::anim::ripple_draw(anim);
    if (slide > 0.5f) ImGui::Unindent(slide);
    ImGui::EndChild();
    if (n != 0) ImGui::PopStyleColor(n);
    if (anim) ImGui::PopStyleVar();   // the fade pushed by frame_begin
}
#endif

// P1.5: the only event this add-on subscribes to that is raised on the GAME's
// render thread with the GAME's command list open. Everything it does is
// one-shot and self-disarming; after a single frame is captured it never
// touches that list again.
//
// The handle conversions live here rather than in gpu1_context.cpp so that
// file keeps its rule of holding no ReShade types - it takes the two native
// pointers and nothing else. get_native() returns uint64_t, not a pointer,
// so these are reinterpret_cast and not static_cast (P0_RECORD section 09).
// L3. Fired after ReShade has submitted the effects list for this frame and
// before the swapchain presents it - which is exactly the ordering the
// next-frame signal in stream_on_finish_effects was working around.
// ---- R138: THE GAME'S EFFECT RUNTIME NEVER RAN EFFECTS ----
//
// MEASURED on the issue 15 reporter's 007 First Light, eleven runs: no
// [P1.6] GAME line, no [R63], no arm, and NOTHING IN THE LOG SAYING WHY.
//
// The cause is structural and it is ours. Everything on the game side - the
// preset probe, the P9.1 frame tick, and the depth tap that keeps ReShade's
// depth buffer alive - hangs off reshade_finish_effects. That event only
// fires when ReShade actually runs an effect pass. On a runtime that loaded
// no effects it never fires at all, so every one of those goes silent
// together and the bridge waits for a depth buffer that nothing will ever
// produce.
//
// His log is the proof: 14 effects compiled, "[P1.6] BRIDGE ... 0 of 14", and
// no GAME line of any kind. The effects landed on the bridge runtime; the
// game's runtime enumerated nothing, so it never finished effects, so the
// add-on never heard from it.
//
// An absence cannot be seen by the code that the absence silences. So this
// counts PRESENTS, which arrive whatever the effect runtime is doing, and
// says so once when the game has presented plenty of frames and never once
// finished an effect pass. 600 is AutoArm's own threshold, deliberately: if
// the stream is about to try arming, this has already been decided.
std::atomic<bool> g_game_fx_seen{false};
std::atomic<unsigned long long> g_game_presents{0};
std::atomic<bool> g_r138_said{false};

// V65. See dcomp_set_visible. Returns false ALWAYS - true would block the
// overlay from opening, which is the opposite of the point. Registered
// unconditionally and inert when DcompOverlay=0, the same pattern the `present`
// subscription below already uses.
// ---- R158: ONE KEY, BOTH RUNTIMES ----
//
// THE DEFECT. With DcompOverlay 0 on one display the bridge is a real window
// over the game, and its ReShade runtime has its own overlay with its own key
// binding. Open the panel there and the bridge window holds the focus; the
// game is behind it and does not get the clicks, up to and including its own
// quit. R156 tried to solve it by removing the window while a panel was open
// and that disturbed the game's overlay, so the window stays.
//
// What is left is to stop the two runtimes disagreeing. If one keypress opens
// BOTH panels and the next closes both, then whichever window has the focus,
// the panel in front of the person is open and the other one is not sitting
// there holding a state nobody asked for.
//
// effect_runtime::open_overlay(bool, input_source) is API 20 and does exactly
// this. Two things make it delicate and both are handled below.
//
// ONE: THREADS. reshade_open_overlay fires on the thread of the runtime that
// fired it, and the two runtimes live on different threads - the game's render
// thread and the bridge thread. Calling into the other runtime from here is
// the same cross-thread move that V62 through V64 and then R156 were all spent
// learning not to make. So nothing is called across: a pending value is
// stored, and each runtime applies ITS OWN pending value from
// on_reshade_finish_effects, which runs on its own thread. The cost is one
// frame of skew on a panel toggle, which is not perceptible.
//
// TWO: THE ECHO. open_overlay fires reshade_open_overlay for the runtime it
// was called on. Mirrored blindly that is a ping-pong between the two
// runtimes that never settles. The echo flag below is set immediately before
// the call and consumed by the event it causes, so a mirrored open produces
// no further mirroring. It is PER RUNTIME rather than one global flag: a
// single flag lives on both threads at once and would swallow a real keypress
// on one runtime while the other was echoing.
//
// A runtime whose effect runtime never runs effects never applies its pending
// value. That degrades to today's behaviour - each key works on its own
// runtime - rather than to a stuck panel, which is the right direction.
static std::atomic<void *> g_rt_game{nullptr};
static std::atomic<void *> g_rt_bridge{nullptr};

// -1 nothing pending, 0 close, 1 open.
static std::atomic<int> g_ov_pend_game{-1};
static std::atomic<int> g_ov_pend_bridge{-1};
static std::atomic<int> g_ov_source{0};
static std::atomic<bool> g_ov_echo_game{false};
static std::atomic<bool> g_ov_echo_bridge{false};

// R158. Classified here rather than in on_reshade_finish_effects because that
// event never fires on a runtime that runs no effects - measured on 007 First
// Light, where the GAME runtime enumerated nothing for a whole session (see
// R138). init_effect_runtime fires for every runtime either way.
static void on_init_effect_runtime(reshade::api::effect_runtime *runtime)
{
    sw2_stack("init_effect_runtime");   // SW2
    if (runtime == nullptr) return;
    reshade::api::device *dev = runtime->get_device();
    if (dev == nullptr || dev->get_api() != reshade::api::device_api::d3d12) return;

    mgpu::adapter::selection_result sel;
    mgpu::adapter::get_selection(sel);
    if (!sel.game_luid_known) return;

    auto *d12 = reinterpret_cast<ID3D12Device *>(dev->get_native());
    if (d12 == nullptr) return;
    const LUID l = d12->GetAdapterLuid();
    const bool is_game = (l.LowPart == sel.game_luid.LowPart &&
                          l.HighPart == sel.game_luid.HighPart);

    if (is_game) g_rt_game.store(runtime, std::memory_order_relaxed);
    else         g_rt_bridge.store(runtime, std::memory_order_relaxed);
    mgpu::live_panel::note_runtime(runtime, is_game);   // PP1; off: returns at once
}

// R158. A runtime is reset on a swapchain resize, not only at shutdown, so a
// stale pointer here is a real hazard rather than a tidiness question. Cleared
// by identity: whichever slot holds this pointer loses it, and the pending
// value goes with it so a resize cannot deliver a toggle to a dead runtime.
// EX1 (IN90): is this the GAME's device (not the bridge card's)? D3D11 is
// always the game's (the bridge is D3D12). D3D12: the game's adapter when
// known; otherwise anything but the selected bridge card. Destroy/init events
// only - never per frame.
static bool ex_is_game_device(reshade::api::device *d)
{
    if (d == nullptr) return false;
    if (d->get_api() == reshade::api::device_api::d3d11) return true;
    if (d->get_api() != reshade::api::device_api::d3d12) return false;
    auto *d12 = reinterpret_cast<ID3D12Device *>(static_cast<uintptr_t>(d->get_native()));
    if (d12 == nullptr) return false;
    mgpu::adapter::selection_result sel;
    mgpu::adapter::get_selection(sel);
    const LUID l = d12->GetAdapterLuid();
    if (sel.game_luid_known) return l.LowPart == sel.game_luid.LowPart && l.HighPart == sel.game_luid.HighPart;
    if (sel.valid) return !(l.LowPart == sel.selected_luid.LowPart && l.HighPart == sel.selected_luid.HighPart);
    return false;   // nothing known yet: not evidence either way
}
// EX1: evaluate at a destroy event; on "closing", signal the bridge thread's
// ordered teardown (fg present -> stream -> GPU 1). Signal only - the game's
// thread never waits here.
static void ex_evaluate(bool game_queue_released)
{
    if (mgpu::gpu1::ex_check(game_queue_released))
        mgpu::worker::stop();
}

// XT1 (IN85, log only) + EX1 evidence: the game releasing a queue.
static void on_destroy_command_queue(reshade::api::command_queue *queue)
{
    if (queue == nullptr || queue->get_device() == nullptr) return;
    reshade::api::device *qd = queue->get_device();
    const bool game_dev = ex_is_game_device(qd);
    if (qd->get_api() == reshade::api::device_api::d3d12)
    {
        void *qn = reinterpret_cast<void *>(static_cast<uintptr_t>(queue->get_native()));
        // XT2 (diagnostic builds): this dying queue still holds its device until
        // its Release ends (ReShade 6.8), so the device count is safe to read.
        mgpu::calibrator::xt2_read_if_device(reinterpret_cast<void *>(static_cast<uintptr_t>(qd->get_native())));
        mgpu::gpu1::exit_trace("destroy_command_queue", qn, true, nullptr);
    }
    ex_evaluate(game_dev);
}

static void on_destroy_effect_runtime(reshade::api::effect_runtime *runtime)
{
    if (runtime == nullptr) return;
    mgpu::gpu1::exit_trace("destroy_effect_runtime (ReShade's 'Destroyed runtime environment')",
                           nullptr, false, runtime->get_hwnd());   // XT1 (IN85): log only
    ex_evaluate(false);   // EX1 (IN90)
    {   // PO4: ReShade's menu cannot be open on a runtime that is going away
        void *exp = (void *)runtime;
        g_rs_menu.compare_exchange_strong(exp, nullptr, std::memory_order_relaxed);
    }
    mgpu::live_panel::runtime_destroyed(runtime);   // PP1; off: returns at once
    // R160. The POINTER is left alone and only the pending state is dropped.
    //
    // Clearing the pointer here is what killed the mirror at arm: a recreate
    // fires this, and nothing was guaranteed to put the pointer back. A stale
    // pointer is not the hazard it looks like either, because the only use of
    // it is an identity comparison against the runtime that just fired an
    // event - a dead runtime never fires one, so it never matches, and
    // R160's re-latch in on_reshade_finish_effects overwrites the slot with
    // the live pointer on the next frame that runtime draws.
    //
    // What MUST be dropped is the pending toggle. A value queued for a runtime
    // that is being torn down would otherwise be delivered to the recreated
    // one, opening a panel nobody asked for after an arm or a resize.
    void *r = runtime;
    if (g_rt_game.load(std::memory_order_relaxed) == r)
    {
        g_ov_pend_game.store(-1, std::memory_order_relaxed);
        g_ov_echo_game.store(false, std::memory_order_relaxed);
    }
    else if (g_rt_bridge.load(std::memory_order_relaxed) == r)
    {
        g_ov_pend_bridge.store(-1, std::memory_order_relaxed);
        g_ov_echo_bridge.store(false, std::memory_order_relaxed);
    }
    mgpu::live_panel::set_picture_panel(r, false);   // PW1: never drawn on a runtime that is going away
}

//
// R156 WAS HERE AND WAS REVERTED. It added an `else` that hid the bridge
// WINDOW while any overlay was open, mirroring what this function already does
// to the composed visual. The hiding itself worked - the game took clicks
// immediately - but with the window gone the GAME's own ReShade overlay
// sizzled, measured 2026-09-17. Do not reintroduce it: the defect is not in
// the trigger or the gating, both of which were correct, it is that removing
// the bridge's window from the desktop while the game is presenting disturbs
// the game's own overlay. DcompOverlay=1 does not have this problem because
// unrooting a visual is not the same operation as hiding a window.
// ---- PO1: PANEL ONLY (PanelOnly=1, the default; needs PanelOverPicture=1) ----
//
// Home shows the MGPU panel by itself: ReShade's open on the game's runtime is
// refused (the API's own way: return true from reshade_open_overlay) and the
// panel is drawn in its own window from reshade_overlay, which ReShade raises
// every frame whether its menu is open or not. Where the panel is shown is
// the same as before: on the neural picture (DcompOverlay), on the picture's
// runtime (BT5, picture on top), otherwise on the game's runtime.
// Not taken over, so they behave exactly as before: every close, our own
// re-opens (echo), Shift+Home and the panel's "ReShade menu" button (they open
// ReShade's menu with the panel in it), and any case where the panel cannot be
// shown on its own (no picture runtime yet, the picture not on screen).
static void po_close_all()
{
    if (!mgpu::live_panel::po_up()) return;
    mgpu::live_panel::po_mark(false);
    mgpu::live_panel::po_set(nullptr, false);
    if (mgpu::gpu1::dcomp_overlay_mode() && mgpu::live_panel::live()) mgpu::live_panel::set_live(false);
    if (mgpu::gpu1::bw_active() && mgpu::gpu1::bw_panel())
    {
        mgpu::gpu1::bw_set_panel(false);
        mgpu::live_panel::set_picture_panel(nullptr, false);
    }
    mgpu::diag::info("[MGPU][PO1] panel closed; the game's input is released.");
}

// The banner button (from the panel's own draw on runtime rt) and Shift+Home
// (PO2, from the game's runtime, rt = the game's runtime): ReShade's own menu,
// opened the way Home opened it before PO1, the MGPU panel inside it.
// ---- PO4: GETTING OUT OF RESHADE'S MENU ----
// REPORTED 2026-11-22 (RoboCop, IN73): once ReShade's menu was open the only way
// out was Home, then Home again for the MGPU panel. Now: Esc closes ReShade's
// menu (ReShade itself has no Esc for it, and on the picture it never has the
// keyboard focus anyway); Shift+Home, or the "MGPU only" button on the panel
// inside it, closes it and opens the MGPU panel by itself.
// (g_rs_menu and g_po_switch are declared above draw_mgpu_overlay, which reads them.)
static std::atomic<unsigned long long> g_po_back_until{0};   // waiting for the close to land (ms)
static std::atomic<bool>   g_po_own_once{false};  // the next open is ours even with Shift still held

// Game thread only. Closes ReShade's menu the way the mode closes it: on the
// game's own runtime directly; on the picture / neural picture as Home does
// (the hand-over toggles it shut). po_allow: Shift may be held (Shift+Home).
static void po_close_reshade_menu(reshade::api::effect_runtime *grt)
{
    void *m = g_rs_menu.load(std::memory_order_relaxed);
    if (m == nullptr || grt == nullptr) return;
    if (m == (void *)grt) grt->open_overlay(false, reshade::api::input_source::keyboard);
    else
    {
        mgpu::live_panel::po_allow_reshade_once();
        grt->open_overlay(true, reshade::api::input_source::keyboard);
    }
}

static void po_open_reshade_menu_why(reshade::api::effect_runtime *rt, const char *why)
{
    void *b = g_rt_bridge.load(std::memory_order_relaxed);
    const bool dmode = mgpu::gpu1::dcomp_overlay_mode();
    const bool dc = dmode && b != nullptr && mgpu::gpu1::dcomp_visual_rooted();
    const bool bt = !dmode && mgpu::gpu1::bw_active() && b != nullptr &&
                    (mgpu::gpu1::bw_on_top() || mgpu::gpu1::bw_panel());
    if (!mgpu::live_panel::po_up())   // ReShade's menu already open the old way: leave it
    {
        if (dc && mgpu::live_panel::live()) return;
        if (bt && mgpu::gpu1::bw_panel()) return;
    }
    po_close_all();
    g_ov_source.store((int)reshade::api::input_source::keyboard, std::memory_order_relaxed);
    if (dc)        // on the neural picture
    {
        mgpu::live_panel::set_live(true);
        g_ov_pend_bridge.store(1, std::memory_order_relaxed);
    }
    else if (bt)   // on the picture's runtime
    {
        mgpu::gpu1::bw_set_panel(true);
        g_ov_pend_bridge.store(1, std::memory_order_relaxed);
    }
    else if (rt != nullptr)   // the game's runtime, on its own thread: open it directly
    {
        mgpu::live_panel::po_allow_reshade_once();
        rt->open_overlay(true, reshade::api::input_source::keyboard);
    }
    char l[200];
    snprintf(l, sizeof l, "[MGPU][PO1] %s: ReShade's own menu opened (the MGPU panel is in it).", why);
    mgpu::diag::info(l);
}
static void po_open_reshade_menu(reshade::api::effect_runtime *rt) { po_open_reshade_menu_why(rt, "\"ReShade\" button"); }
static void po_shift_home(reshade::api::effect_runtime *rt)
{
    // PO4: Shift+Home toggles - from ReShade's menu back to the MGPU panel.
    if (g_rs_menu.load(std::memory_order_relaxed) != nullptr && !mgpu::live_panel::po_up())
    {
        g_po_switch.store(true, std::memory_order_relaxed);
        return;
    }
    po_open_reshade_menu_why(rt, "Shift+Home");
}

// PO4: every frame on the game's runtime (its own thread), panel-only mode.
static void po_tick(reshade::api::effect_runtime *grt)
{
    const unsigned long long now = GetTickCount64();
    // Esc closes ReShade's menu (not during a hotkey capture - Esc cancels it there).
    static int esc_prev = 0;
    const int esc = mgpu::hotkeys::key_down(VK_ESCAPE) ? 1 : 0;
    if (esc != 0 && esc_prev == 0 && g_rs_menu.load(std::memory_order_relaxed) != nullptr &&
        !mgpu::live_panel::po_up() && mgpu::hotkeys::capturing() < 0)
    {
        po_close_reshade_menu(grt);
        mgpu::diag::info("[MGPU][PO4] Esc: ReShade's menu closed.");
    }
    esc_prev = esc;
    // Shift+Home / the "MGPU only" button: close ReShade's menu, then open the
    // panel by itself once the close has landed (2 s at most).
    if (g_po_switch.exchange(false, std::memory_order_relaxed))
    {
        po_close_reshade_menu(grt);
        g_po_back_until.store(now + 2000ull, std::memory_order_relaxed);
    }
    const unsigned long long until = g_po_back_until.load(std::memory_order_relaxed);
    if (until != 0)
    {
        const bool closed = g_rs_menu.load(std::memory_order_relaxed) == nullptr &&
                            !(mgpu::gpu1::bw_active() && mgpu::gpu1::bw_panel()) &&
                            !(mgpu::gpu1::dcomp_overlay_mode() && mgpu::live_panel::live());
        if (closed)
        {
            g_po_back_until.store(0, std::memory_order_relaxed);
            g_po_own_once.store(true, std::memory_order_relaxed);            // Shift may still be down
            grt->open_overlay(true, reshade::api::input_source::keyboard);   // po_handle: the panel by itself
            mgpu::diag::info("[MGPU][PO4] ReShade's menu closed - back to the MGPU panel by itself.");
        }
        else if (now > until) g_po_back_until.store(0, std::memory_order_relaxed);
    }
}

// True = handled here (the open is refused). False = the code below decides.
static bool po_handle(reshade::api::effect_runtime *runtime, bool open)
{
    if (runtime == nullptr || !open || !mgpu::live_panel::panel_only()) return false;
    void *g = g_rt_game.load(std::memory_order_relaxed);
    void *b = g_rt_bridge.load(std::memory_order_relaxed);
    void *r = runtime;
    if (g != nullptr && r != g) return false;                                 // only the key on the game's runtime
    if (g_ov_echo_game.load(std::memory_order_relaxed)) return false;         // our own re-open
    if (mgpu::live_panel::po_take_allow()) return false;                      // the banner button
    // Shift+Home: refused here - PO2 opens ReShade's menu from the keyboard hook
    // (with ForceShortcutModifiers=0 ReShade also reports it; this keeps it to one open).
    if (!g_po_own_once.exchange(false, std::memory_order_relaxed) &&   // PO4: the switch back
        !mgpu::hotkeys::overlay_key_has_shift() && mgpu::hotkeys::key_down(VK_SHIFT)) return true;

    if (mgpu::gpu1::dcomp_overlay_mode())
    {
        if (b == nullptr || !mgpu::gpu1::dcomp_visual_rooted()) return false;   // no picture: as before
        if (mgpu::live_panel::live() && !mgpu::live_panel::po_up()) return false;   // ReShade's menu is up: Home closes it as before
        if (mgpu::live_panel::live()) { po_close_all(); return true; }
        mgpu::live_panel::set_live(true);
        mgpu::live_panel::note_opened_on(mgpu::live_panel::host_target(b), true);
        mgpu::live_panel::po_mark(true);
        mgpu::diag::info("[MGPU][PO1] panel opened by itself on the neural picture (ReShade's menu stays "
                         "closed; Shift+Home opens it). The game's input is blocked while it is drawn.");
        return true;
    }
    if (mgpu::gpu1::bw_active() && b != nullptr && (mgpu::gpu1::bw_on_top() || mgpu::gpu1::bw_panel()))
    {
        if (mgpu::gpu1::bw_panel() && !mgpu::live_panel::po_up()) return false;   // ReShade's menu is up: as before
        if (mgpu::gpu1::bw_panel()) { po_close_all(); return true; }
        mgpu::gpu1::bw_set_panel(true);   // the picture window takes the mouse; the game's input is blocked
        mgpu::live_panel::set_picture_panel(b, true);
        mgpu::live_panel::po_mark(true);
        mgpu::diag::info("[MGPU][PO1] panel opened by itself on the picture (ReShade's menu stays closed; "
                         "Shift+Home opens it).");
        return true;
    }
    // Plain: on the game's own runtime.
    if (mgpu::live_panel::po_runtime() == r) { po_close_all(); return true; }
    mgpu::live_panel::po_set(r, true);
    mgpu::live_panel::po_mark(true);
    mgpu::diag::info("[MGPU][PO1] panel opened by itself (ReShade's menu stays closed; Shift+Home opens it).");
    return true;
}

static bool on_reshade_open_overlay_impl(reshade::api::effect_runtime *runtime, bool open,
                                         reshade::api::input_source source);
// PO4: the wrapper notes where ReShade's own menu is open (the change goes
// through whenever the handler does not refuse it).
static bool on_reshade_open_overlay(reshade::api::effect_runtime *runtime, bool open,
                                    reshade::api::input_source source)
{
    const bool refused = on_reshade_open_overlay_impl(runtime, open, source);
    if (!refused && runtime != nullptr)
    {
        if (open) g_rs_menu.store((void *)runtime, std::memory_order_relaxed);
        else
        {
            void *exp = (void *)runtime;
            g_rs_menu.compare_exchange_strong(exp, nullptr, std::memory_order_relaxed);
        }
        mgpu::gpu1::ui_rs_menu(g_rs_menu.load(std::memory_order_relaxed) != nullptr);   // LR106: input replay
    }
    return refused;
}
static bool on_reshade_open_overlay_impl(reshade::api::effect_runtime *runtime, bool open,
                                         reshade::api::input_source source)
{
    // HX1: in the bridge-window mode the picture's window is never activated,
    // so ReShade toggling its overlay THERE by itself is a mirror of a press
    // the game's runtime also gets. Halo: Campaign Evolved (GDK) delivered
    // Home to both, the picture's first: it opened the panel, the game's then
    // closed it (a flash on every press).
    // IN92 refused only a keyboard toggle with the key still held; IN93 only a
    // keyboard toggle. Neither fired: ReShade 6.8 (runtime_gui.cpp, draw_gui)
    // tags a key-triggered toggle with the window's last NAVIGATION source -
    // MOUSE on the picture, whose panel is only ever used with the mouse. And
    // ReShade toggles by itself only on the overlay key, Esc or the gamepad
    // combination - all mirrored here. So (IN94) every toggle on the picture's
    // runtime is refused unless it is the add-on's own: the echo of a change it
    // asked for, or its Esc close (live_panel::self_toggle()). The game's
    // runtime handles the press, as in every earlier game; the add-on handles
    // Esc for ReShade's menu on the picture (PO4).
    if (runtime != nullptr &&
        !mgpu::gpu1::dcomp_overlay_mode() && mgpu::gpu1::bw_active() &&
        (void *)runtime == g_rt_bridge.load(std::memory_order_relaxed) &&
        g_rt_game.load(std::memory_order_relaxed) != nullptr &&
        !g_ov_echo_bridge.load(std::memory_order_relaxed) &&
        !mgpu::live_panel::self_toggle())
    {
        static std::atomic<int> said{0};
        if (said.fetch_add(1, std::memory_order_relaxed) < 3)
        {
            char l[260];
            snprintf(l, sizeof l, "[MGPU][HX1] ReShade on the picture tried to %s its overlay by itself (tagged %s) - "
                     "a mirrored press (the picture never has the keyboard); ignored there, the game's runtime "
                     "handles it.", open ? "open" : "close",
                     source == reshade::api::input_source::keyboard ? "keyboard"
                     : source == reshade::api::input_source::mouse ? "mouse"
                     : source == reshade::api::input_source::gamepad ? "gamepad" : "other");
            mgpu::diag::info(l);
        }
        return true;
    }
    if (po_handle(runtime, open)) return true;   // PO1
    if (mgpu::gpu1::dcomp_overlay_mode())
    {
        // PP1: PanelOverPicture (upstream 0.4.0, NO1950). Off: the two shipped
        // lines at the end of this block (V65).
        if (mgpu::live_panel::on())
        {
            void *g = g_rt_game.load(std::memory_order_relaxed);
            void *b = g_rt_bridge.load(std::memory_order_relaxed);
            void *r = runtime;
            const bool r_gpu1 = (r == b) || mgpu::live_panel::is_host(r);

            if (r == g && g_ov_echo_game.exchange(false, std::memory_order_relaxed)) return false;
            if (r_gpu1 && g_ov_echo_bridge.exchange(false, std::memory_order_relaxed))
            {
                mgpu::live_panel::set_live(open);
                return false;
            }
            if (r == g)
            {
                if (b == nullptr || !mgpu::gpu1::dcomp_visual_rooted())
                {
                    // No GPU 1 runtime yet, or the picture is not on screen: the
                    // shipped behaviour (the picture steps aside; with the
                    // scaler the console zoom, SC9, takes over).
                    mgpu::gpu1::dcomp_set_visible(!open);
                    return false;
                }
                if (!open) return false;
                const bool want = !mgpu::live_panel::live();
                mgpu::live_panel::set_live(want);
                g_ov_source.store((int)source, std::memory_order_relaxed);
                g_ov_pend_bridge.store(want ? 1 : 0, std::memory_order_relaxed);
                mgpu::diag::info(want
                    ? "[MGPU][R294] panel open: refused on the game's runtime, opened on the GPU 1 runtime over "
                      "the neural picture. The game's input is blocked while the panel is drawn (R293)."
                    : "[MGPU][R294] panel close: the GPU 1 runtime's panel is closed; the game's input is released.");
                return true;    // ReShade leaves the overlay closed on the game's runtime
            }
            if (r_gpu1)
            {
                mgpu::live_panel::set_live(open);
                return false;
            }
            return false;
        }
        mgpu::gpu1::dcomp_set_visible(!open);
        return false;   // dcomp mode has no window to disagree with
    }

    // BT5: with PanelOverPicture=1 the overlay key opens the panel on the
    // PICTURE's own runtime (the bridge window, full screen) instead of in the
    // game's 1440p window behind it - the same as PP1 does in DcompOverlay=1.
    // The key reaches the game's runtime (the game has the focus); that open
    // is refused and handed over, and the next press closes it the same way.
    if (mgpu::gpu1::bw_active() && runtime != nullptr && mgpu::live_panel::on())
    {
        void *g = g_rt_game.load(std::memory_order_relaxed);
        void *b = g_rt_bridge.load(std::memory_order_relaxed);
        void *r = runtime;
        if (r == g && g_ov_echo_game.exchange(false, std::memory_order_relaxed)) return false;
        if (r == b && g_ov_echo_bridge.exchange(false, std::memory_order_relaxed))
        {
            mgpu::gpu1::bw_set_panel(open);
            mgpu::live_panel::set_picture_panel(r, open);   // PW1: the panel's own window on the picture
            return false;
        }
        if (r == b)   // closed from the panel itself
        {
            mgpu::gpu1::bw_set_panel(open);
            mgpu::live_panel::set_picture_panel(r, open);   // PW1
            return false;
        }
        if (r == g && b != nullptr && (mgpu::gpu1::bw_on_top() || mgpu::gpu1::bw_panel()))
        {
            if (!open) return false;
            const bool want = !mgpu::gpu1::bw_panel();
            g_ov_source.store((int)source, std::memory_order_relaxed);
            g_ov_pend_bridge.store(want ? 1 : 0, std::memory_order_relaxed);
            mgpu::gpu1::bw_set_panel(want);
            mgpu::diag::info(want ? "[MGPU][BT5] overlay key: panel opened on the picture (the game's own overlay "
                                    "stays closed)."
                                  : "[MGPU][BT5] overlay key: panel on the picture closed.");
            return true;    // ReShade leaves the overlay closed on the game's runtime
        }
    }
    // BT1/BT2: without PanelOverPicture the picture steps behind the game's
    // window while the game's own overlay is open (the panel is drawn there).
    if (mgpu::gpu1::bw_active() && runtime != nullptr && (void *)runtime == g_rt_game.load(std::memory_order_relaxed))
        mgpu::gpu1::bw_set_aside(open);

    // R158. See above. Gated to the one measured configuration.
    if (!mgpu::gpu1::dcomp_explicit_off_single_display()) return false;

    void *g = g_rt_game.load(std::memory_order_relaxed);
    void *b = g_rt_bridge.load(std::memory_order_relaxed);
    void *r = runtime;

    // Consume our own echo BEFORE deciding to mirror, or this open is
    // attributed to the person and bounced back to where it came from.
    if (r == g && g_ov_echo_game.exchange(false, std::memory_order_relaxed))   return false;
    if (r == b && g_ov_echo_bridge.exchange(false, std::memory_order_relaxed)) return false;

    // Both runtimes have to be known. Until the second one initialises this
    // does nothing, which is today's behaviour rather than half of the new one.
    if (g == nullptr || b == nullptr) return false;

    g_ov_source.store((int)source, std::memory_order_relaxed);
    if      (r == g) g_ov_pend_bridge.store(open ? 1 : 0, std::memory_order_relaxed);
    else if (r == b) g_ov_pend_game.store(open ? 1 : 0, std::memory_order_relaxed);
    else             return false;   // neither: nothing to mirror to

    // R160. SAID ONCE, because R158 shipped with no logging at all and a whole
    // run came back as "it stopped working" with nothing in the file to say at
    // which link. One line proves the mirror was reached; the absence of it
    // now means the gate or the identity, not the apply.
    {
        static std::atomic<bool> said{false};
        if (!said.exchange(true, std::memory_order_relaxed))
            mgpu::diag::info("[MGPU][R160] overlay mirror is live - a keypress on one runtime is "
                             "now queued for the other. Said once. IF THE KEY STOPS MOVING BOTH "
                             "PANELS LATER IN THE RUN this line is still the last word on it: "
                             "the queue is refilled from the runtime's own frame, so the link "
                             "that can still fail is the apply, not the identity.");
    }

    return false;   // never block the overlay that was actually asked for
}

// ---- HP1: THE PRESENT-TIME FALLBACK HOOK ----
//
// The bridge is fed from reshade_finish_effects on the GAME's runtime. That
// event only fires when the game's ReShade runtime runs an effect pass (R138,
// R166), so on an install where it never does, the bridge never arms and the
// log can only report the absence. HookPoint (mgpu.ini) picks the feed:
//   0 auto (default): the effect event; if the game has presented 1800 frames
//     on its own adapter without ONE effect pass on its runtime, the bridge is
//     fed from the present event instead, until the effect event starts.
//     (1800 presents, not 600: a slow first compile must not trip it.)
//   1 effect event only (0.2.5 behaviour, no fallback).
//   2 present event always (testing / problem titles).
// The present feed copies the back buffer as the game is about to present
// it: in PRESENT state, so it is wrapped in present -> render_target and back,
// on ReShade's immediate list for the game's queue, flushed before the
// bridge's own present signal below. Depth comes from the tap only if the
// tap's effect runs (never in the auto fallback; one frame behind with 2).
static std::atomic<int>  g_hook_point{-1};
static std::atomic<bool> g_hp_active{false};   // the present path is feeding the stream
static std::atomic<bool> g_hp_fed{false};      // fed this frame: finish_effects must not feed it again
static std::atomic<bool> g_game_fx_game{false};   // an effect pass ran on the GAME's runtime
static unsigned long long g_hp_presents = 0;   // game render thread only
static const unsigned long long HP_AUTO_AFTER = 1800ull;   // 3x R138's 600: a slow first effect compile is not a dead runtime

static int hook_point()
{
    int v = g_hook_point.load(std::memory_order_relaxed);
    if (v >= 0) return v;
    v = mgpu::gpu1::ui_ini_read("HookPoint", 0);
    if (v < 0 || v > 2) v = 0;
    int expect = -1;
    if (g_hook_point.compare_exchange_strong(expect, v, std::memory_order_relaxed))
    {
        if (v == 1)
            mgpu::diag::info("[MGPU][HP1] HookPoint=1: the bridge is fed from the effect event only (no present-time fallback).");
        else if (v == 2)
            mgpu::diag::warn("[MGPU][HP1] HookPoint=2: the bridge is fed from the PRESENT event on every frame. For titles where "
                             "the effect event never arms. Depth from the tap is one frame behind here; MVecTap is not used.");
    }
    return g_hook_point.load(std::memory_order_relaxed);
}

static bool hp_is_game_chain(reshade::api::swapchain *swapchain)
{
    reshade::api::device *dev = swapchain->get_device();
    if (dev == nullptr || dev->get_api() != reshade::api::device_api::d3d12) return false;
    if (mgpu::dx11producer::on()) return false;
    mgpu::adapter::selection_result sel;
    mgpu::adapter::get_selection(sel);
    if (!sel.game_luid_known) return false;
    auto *d12 = reinterpret_cast<ID3D12Device *>(dev->get_native());
    if (d12 == nullptr) return false;
    const LUID l = d12->GetAdapterLuid();
    return l.LowPart == sel.game_luid.LowPart && l.HighPart == sel.game_luid.HighPart;
}

static void hp_present_feed(reshade::api::command_queue *queue, reshade::api::swapchain *swapchain)
{
    if (queue == nullptr || swapchain == nullptr) return;
    const int hp = hook_point();
    if (hp == 1) return;
    if (!hp_is_game_chain(swapchain)) return;
    if (hp == 0)
    {
        if (g_game_fx_game.load(std::memory_order_relaxed))
        {
            if (g_hp_active.exchange(false, std::memory_order_relaxed))
            {
                mgpu::gpu1::set_hook_present_active(false);
                mgpu::diag::info("[MGPU][HP1] the game's effect event has started: the present-time feed hands over to it.");
            }
            return;
        }
        if (++g_hp_presents < HP_AUTO_AFTER) return;
    }
    reshade::api::command_list *cl = queue->get_immediate_command_list();
    const reshade::api::resource bb = swapchain->get_current_back_buffer();
    if (cl == nullptr || bb.handle == 0)
    {
        static bool said = false;
        if (!said)
        {
            said = true;
            mgpu::diag::warn("[MGPU][HP1] present-time feed unavailable: ReShade gave no command list or back buffer "
                             "for the game's queue. The bridge stays on the effect event.");
        }
        return;
    }
    if (!g_hp_active.exchange(true, std::memory_order_relaxed))
    {
        mgpu::gpu1::set_hook_present_active(true);
        char l[400];
        snprintf(l, sizeof l,
                 "[MGPU][HP1] %s: the bridge is now fed from the PRESENT event (the game's back buffer as it is presented). "
                 "No depth from the tap in this mode unless its effect runs; set Depth=0 or DepthHoldMax if the arm holds for depth.",
                 (hp == 2) ? "HookPoint=2"
                           : "AUTO FALLBACK - 1800 presents on the game's adapter and no effect pass on its ReShade runtime");
        mgpu::diag::warn(l);
    }

    // The frame ticks the effect path would have given these (R238, R253).
    mgpu::calibrator::note_frame();
    mgpu::mvec_census::note_frame();
    {   // R103: the game's own velocity handle, when the calibrator has one
        mgpu::calibrator::table ct;
        if (mgpu::calibrator::read(ct) && (ct.have & mgpu::calibrator::KEY_MVEC) != 0u)
            mgpu::probe::set_mvec_override(ct.mvec);
    }
    const unsigned long long depth_h = (hp == 2) ? mgpu::probe::depth_source() : 0ull;
    const unsigned long long mvec_h  = mgpu::probe::mvec_source();
    const reshade::api::resource depth_res = { depth_h };

    cl->barrier(bb, reshade::api::resource_usage::present, reshade::api::resource_usage::render_target);
    if (depth_h != 0)
        cl->barrier(depth_res, reshade::api::resource_usage::shader_resource,
                               reshade::api::resource_usage::copy_source);
    mgpu::gpu1::stream_on_finish_effects(
        reinterpret_cast<void *>(static_cast<uintptr_t>(cl->get_native())),
        reinterpret_cast<void *>(static_cast<uintptr_t>(queue->get_native())),
        static_cast<unsigned long long>(bb.handle), depth_h, mvec_h);
    if (depth_h != 0)
        cl->barrier(depth_res, reshade::api::resource_usage::copy_source,
                               reshade::api::resource_usage::shader_resource);
    cl->barrier(bb, reshade::api::resource_usage::render_target, reshade::api::resource_usage::present);
    queue->flush_immediate_command_list();
    g_hp_fed.store(true, std::memory_order_relaxed);
}

static void on_present(reshade::api::command_queue *queue,
                       reshade::api::swapchain *swapchain,
                       const reshade::api::rect *, const reshade::api::rect *,
                       uint32_t, const reshade::api::rect *)
{
    sw2_stack("present");   // SW2
    if (queue == nullptr) return;
    // SO2: a present reached - the milestone a Steam overlay step-over is judged
    // by. One relaxed atomic per frame; the device check runs only for a few
    // seconds after a step-over.
    mgpu::crashlog::note_present(0, 0);
    if (mgpu::crashlog::wants_device_check() && queue->get_device() != nullptr &&
        queue->get_device()->get_api() == reshade::api::device_api::d3d12)
        if (auto *d12 = reinterpret_cast<ID3D12Device *>(static_cast<uintptr_t>(queue->get_device()->get_native())))
            mgpu::crashlog::note_device((long)d12->GetDeviceRemovedReason());
    // HP1: the present-time feed, BEFORE the signal below so the copies it
    // flushes are ahead of it on the game's queue. Inert while the effect
    // event feeds the bridge (HookPoint=0) or always (HookPoint=1).
    hp_present_feed(queue, swapchain);
    // HD2: follow the game's own HDR setting. The bridge's chain is always on the
    // second card's D3D12 device, so a D3D11 chain or a D3D12 chain on the game's
    // card is the game's. ReShade tracks the colour space the game sets.
    if (swapchain != nullptr)
        if (reshade::api::device *sd = swapchain->get_device())
            if (sd->get_api() == reshade::api::device_api::d3d11 || hp_is_game_chain(swapchain))
                mgpu::hdr::note_game_colour_space((int)swapchain->get_color_space());
    // 0.3.1 backport: SignalAt=1 signals the game's D3D12 queue here. A D3D11
    // game's "queue" is its immediate context - never cast that to a D3D12
    // queue. The DX11 producer signals on its own queue in finish_effects.
    if (queue->get_device() != nullptr && queue->get_device()->get_api() == reshade::api::device_api::d3d12)
        mgpu::gpu1::stream_on_present(
            reinterpret_cast<void *>(static_cast<uintptr_t>(queue->get_native())));

    // ---- R166: THE OVERLAY MIRROR APPLIES FROM PRESENT, NOT FROM EFFECTS ----
    //
    // MEASURED twice on The Blood of Dawnwalker. R158 put the apply in
    // reshade_finish_effects and R160 proved the queue was being filled - its
    // "mirror is live" line printed and the key still moved one panel. The
    // remaining link is the one R160's own text named, and the log says why in
    // a line that has been there all along:
    //
    //   [R53] TECHNIQUE LANE: BRIDGE runtime | 1 technique(s) enumerated
    //   0 of 1 techniques ENABLED
    //
    // reshade_finish_effects fires when ReShade FINISHES AN EFFECT PASS. A
    // runtime with no enabled technique has no pass to finish, so the bridge
    // runtime simply stops delivering that event - and with it the apply. This
    // is R138's rule for the third time in this file: DO NOT HANG WORK OFF THE
    // EFFECT EVENT UNLESS THE WORK IS ABOUT EFFECTS.
    //
    // present arrives whatever the effect runtime is doing, once per
    // swapchain, ON THE THREAD THAT PRESENTS IT - which is the game's render
    // thread for the game's chain and the bridge thread for the bridge's. So
    // this keeps the one property that made the deferral necessary (the call
    // lands on the runtime's own thread) and drops the dependency that broke
    // it. The runtime POINTER still comes from R160's re-latch and from
    // init_effect_runtime; only the moment of the call moved.
    if (swapchain != nullptr && (mgpu::gpu1::dcomp_explicit_off_single_display() ||
                                 (mgpu::live_panel::on() && mgpu::gpu1::dcomp_overlay_mode()) ||   // PP1
                                 (mgpu::live_panel::on() && mgpu::gpu1::bw_active())))             // BT5
    {
        reshade::api::device *pd = swapchain->get_device();
        if (pd != nullptr && pd->get_api() == reshade::api::device_api::d3d12)
        {
            mgpu::adapter::selection_result psel;
            mgpu::adapter::get_selection(psel);
            auto *pd12 = reinterpret_cast<ID3D12Device *>(pd->get_native());
            if (psel.game_luid_known && pd12 != nullptr)
            {
                const LUID pl = pd12->GetAdapterLuid();
                const bool p_is_game = (pl.LowPart == psel.game_luid.LowPart &&
                                        pl.HighPart == psel.game_luid.HighPart);

                // PP1: the game's input is blocked while the panel is drawn over
                // the picture (R293 guard inside); this is the game chain's Present.
                if (p_is_game) mgpu::gpu1::rc2_poll();   // RC2
                if (p_is_game)
                    mgpu::live_panel::block_game_input(
                        (reshade::api::effect_runtime *)g_rt_game.load(std::memory_order_relaxed));
                // BT5: the same while the panel is open on the picture - the game
                // gets no input (and ReShade lifts its pointer clip) until it closes.
                if (p_is_game && mgpu::gpu1::bw_panel())
                    if (auto *grt = (reshade::api::effect_runtime *)g_rt_game.load(std::memory_order_relaxed))
                        grt->block_input_next_frame();

                std::atomic<int>  &pend = p_is_game ? g_ov_pend_game : g_ov_pend_bridge;
                std::atomic<bool> &echo = p_is_game ? g_ov_echo_game : g_ov_echo_bridge;
                const bool live_mode = mgpu::live_panel::on() && mgpu::gpu1::dcomp_overlay_mode();
                void *bslot = g_rt_bridge.load(std::memory_order_relaxed);
                void *target = p_is_game ? g_rt_game.load(std::memory_order_relaxed)
                                         : (live_mode ? mgpu::live_panel::host_target(bslot) : bslot);

                auto *rt = (reshade::api::effect_runtime *)target;
                if (rt != nullptr)
                {
                    if (!p_is_game && live_mode && rt == mgpu::live_panel::host_target(nullptr) &&
                        mgpu::live_panel::take_reopen())
                    {
                        if (mgpu::live_panel::po_up())   // PO1: back by itself, ReShade's menu stays closed
                        {
                            mgpu::live_panel::set_live(true);
                            mgpu::live_panel::note_opened_on((void *)rt, true);
                        }
                        else
                            pend.store(1, std::memory_order_relaxed);   // UI4: as if the overlay key were pressed
                    }
                    const int want = pend.exchange(-1, std::memory_order_relaxed);
                    if (want >= 0)
                    {
                        if (live_mode && !p_is_game)
                            mgpu::live_panel::note_opened_on((void *)rt, want != 0);
                        echo.store(true, std::memory_order_relaxed);
                        rt->open_overlay(want != 0,
                                         (reshade::api::input_source)g_ov_source.load(
                                             std::memory_order_relaxed));
                    }
                }
            }
        }
    }

    // R138. Log-only. Nothing below changes what the bridge does.
    if (swapchain == nullptr || g_r138_said.load(std::memory_order_relaxed)) return;
    if (g_game_fx_seen.load(std::memory_order_relaxed)) return;

    reshade::api::device *sd = swapchain->get_device();
    if (sd == nullptr || sd->get_api() != reshade::api::device_api::d3d12) return;

    mgpu::adapter::selection_result sel;
    mgpu::adapter::get_selection(sel);
    if (!sel.game_luid_known) return;

    auto *sd12 = reinterpret_cast<ID3D12Device *>(sd->get_native());
    if (sd12 == nullptr) return;
    const LUID l = sd12->GetAdapterLuid();
    if (l.LowPart != sel.game_luid.LowPart || l.HighPart != sel.game_luid.HighPart)
        return;

    const unsigned long long n =
        g_game_presents.fetch_add(1, std::memory_order_relaxed) + 1;

    // ---- R143: TELL THE SCREEN, NOT ONLY THE LOG ----
    //
    // Everything below this line writes to ReShade.log. R142 added an idle
    // screen for the missing tap so that the fault would be visible WITHOUT
    // the log - and then fed that screen from log_preset_once, which hangs off
    // reshade_finish_effects like every other depth diagnostic in this project
    // and dies with it. Removing the tap from a runtime with no other effects
    // silenced the enumeration, left the screen's tap state at "not determined
    // yet", and put the screen back on ARMING: the exact failure R142 was
    // written to end, reintroduced by R142's own plumbing.
    //
    // Reaching this line means the two early returns above have already
    // established both halves: the swapchain is the GAME's, and
    // reshade_finish_effects has never fired on it. 600 is R138's threshold
    // and AutoArm's, so the screen changes as the stream starts trying rather
    // than before there is anything to report.
    if (n >= 600) mgpu::gpu1::ui_set_game_fx_absent(true);

    // ---- R140: THE ARM-HELD REPORT, FROM A PATH THAT CANNOT GO SILENT ----
    //
    // THE DEFECT THIS FIXES IS THE LOG, NOT THE STREAM.
    //
    // Eleven runs of 007 First Light on one reporter's machine produced eleven
    // identical non-answers: no arm, and nothing saying why. The reason is
    // structural. EVERY depth diagnostic this project has - [P1.6], [R53],
    // [R63] stream arm HELD, the P9.1 frame tick, the band line - is emitted
    // from reshade_finish_effects. When the game's effect runtime never runs a
    // pass, that event never fires, and all of them go quiet together. The log
    // does not then say "depth is missing". It says NOTHING, which is
    // indistinguishable from "the add-on never loaded".
    //
    // An absence cannot be reported by the code the absence silences. So this
    // reports from on_present, which arrives whatever the effect runtime is
    // doing, and states the WHOLE chain every time rather than the one link
    // that happens to be reachable.
    //
    // Cadence, not spam: first at 600 presents (AutoArm's own threshold, so
    // the first report lands as the stream starts trying), then every 1800.
    // Stops the moment the stream is armed - a held report after the hold has
    // cleared is noise, and noise is what trains people to skip the line that
    // matters.
    if (n >= 600 && (n == 600 || (n % 1800) == 0))
    {
        mgpu::gpu1::ui_state ust{};
        mgpu::gpu1::ui_read(ust);
        if (!ust.armed)
        {
            const unsigned long long tap = mgpu::probe::depth_source();
            const unsigned long long mv  = mgpu::probe::mvec_source();
            mgpu::calibrator::table ct{};
            const bool have_tbl = mgpu::calibrator::read(ct);
            const bool fx = g_game_fx_seen.load(std::memory_order_relaxed);

            char h140[1900];
            snprintf(h140, sizeof h140,
                     "[MGPU][R140] ARM HELD at present %llu | game finish_effects seen: %s | "
                     "depth: tap=0x%llx, game's NGX table=0x%llx | mvec: probe source=0x%llx, "
                     "table=0x%llx. %s READ THE CHAIN LEFT TO RIGHT: a depth tap of 0 with "
                     "finish_effects NO means the game's ReShade runtime has never run an "
                     "effect pass, so mgpu_depth_tap.fx has never executed and nothing is "
                     "keeping a depth buffer alive - that is an install or runtime problem and "
                     "NOT the game. A depth tap of 0 with finish_effects YES means the pass "
                     "runs but ReShade has bound no depth, which is the [R63] case and usually "
                     "clears once a scene is on screen. A non-zero tap here means depth is "
                     "available and something else is holding the arm - read [R78] for the "
                     "velocity lane. This line is printed from the PRESENT path on purpose: "
                     "every other depth line in this log comes from the effect event, and when "
                     "that event is the thing that failed they all disappear together.",
                     n, fx ? "YES" : "NO",
                     tap, have_tbl ? ct.depth : 0ull,
                     mv, have_tbl ? ct.mvec : 0ull,
                     (tap == 0ull && !fx)
                         ? "ERROR 204 - THE GAME'S EFFECT RUNTIME HAS NEVER RUN, AND THAT IS "
                           "THE FAULT. Same code as the bridge window is showing. [R138] above "
                           "states it once with what to check, and "
                           "github.com/davidm71/Neural-coprocessor/issues if that does not "
                           "resolve it."
                         : ((tap == 0ull)
                                ? "The effect pass runs; ReShade has no depth bound yet."
                                : "Depth is available - the hold is elsewhere."));
            mgpu::diag::error(h140);
        }
    }

    if (n < 600) return;
    if (g_r138_said.exchange(true, std::memory_order_relaxed)) return;

    char l138[1500];
    snprintf(l138, sizeof l138,
             "[MGPU][R138] THE GAME'S EFFECT RUNTIME HAS NEVER RUN AN EFFECT PASS - %llu "
             "presents on the game's swapchain and not one reshade_finish_effects event. "
             "THIS IS WHY NOTHING ELSE IS IN THIS LOG. The preset probe, the frame tick and "
             "mgpu_depth_tap.fx all run from that event, so with Depth=1 the stream will "
             "wait forever for a depth buffer that nothing is keeping alive, and it will do "
             "it without an error because there is no failure - there is an absence. WHAT TO "
             "CHECK, in order: (1) does the [MGPU][P1.6] GAME line appear anywhere above - if "
             "only BRIDGE appears, the effects loaded on the wrong runtime; (2) the game's "
             "ReShade.ini [GENERAL] EffectSearchPaths, which must point at the folder holding "
             "mgpu_depth_tap.fx; (3) whether ReShade compiled the effects at all, and how "
             "many - a BRIDGE line reading '0 of N' with no GAME line means all N went to the "
             "bridge. Measured on 007 First Light, 2026-09-15: 14 effects compiled, all of "
             "them enumerated by the BRIDGE runtime, none by the game's. IF THAT DOES NOT "
             "RESOLVE IT: github.com/davidm71/Neural-coprocessor/issues - attach this file.",
             n);
    mgpu::diag::error(l138);
}

static void on_reshade_finish_effects(reshade::api::effect_runtime *runtime,
                                      reshade::api::command_list *cmd_list,
                                      reshade::api::resource_view rtv,
                                      reshade::api::resource_view rtv_srgb)
{
    sw2_stack("finish_effects");   // SW2
    (void)rtv_srgb;
    if (runtime == nullptr || cmd_list == nullptr) return;

    reshade::api::device *dev = runtime->get_device();

    // R138. This event firing at all is the fact the R138 line reports the
    // absence of. Set unconditionally and cheaply; the game/bridge split below
    // refines it, but any finish_effects at all means the runtime is alive.
    g_game_fx_seen.store(true, std::memory_order_relaxed);

    // P12.2/R63. Hoisted, because the depth barrier below is only legal on the
    // GAME runtime's command list while the stream call sits outside the block
    // that knows which runtime this is. Issuing a transition for a GPU 0
    // resource on the bridge runtime's GPU 1 list is not a subtle error.
    bool rt_is_game = false;
    if (dev == nullptr) return;

    // 2026-10-06, Rise of the Tomb Raider in DX11 (DX11_CONTRACT_LEDGER.md
    // section 6): everything below hands D3D12 natives to the capture, the
    // stream and the probe. stream_on_finish_effects casts the queue native
    // to ID3D12CommandQueue and calls GetDevice on it once per process for
    // the Reflex residue clear; on a D3D11 runtime that native is an
    // ID3D11DeviceContext, whose same vtable slot is VSSetConstantBuffers.
    // That was the crash on every DX11 title at the first finish_effects,
    // whatever the ini. A non-D3D12 runtime has nothing for this handler -
    // except the R227 DX11 producer, which takes the D3D11 natives and feeds
    // the existing producer on its own D3D12 device (see dx11_producer.hpp).
    if (dev->get_api() != reshade::api::device_api::d3d12)
    {
        if (dev->get_api() == reshade::api::device_api::d3d11 && mgpu::dx11producer::on())
        {
            // The depth tap, resolved the same way as on D3D12 (R63): the
            // probe reads MGPU_DepthOutTex through ReShade's API, which is
            // API-neutral, and publishes the native handle - an
            // ID3D11Texture2D here.
            mgpu::probe::note_effects(runtime, cmd_list);
            // R238: the calibrator's frame counter is what hook_evaluate11's
            // once-per-frame copy filter compares against; the D3D12 branch
            // advances it below and this branch never reached that line, so
            // every evaluate after the first was skipped (TR-14: vectors=1).
            mgpu::calibrator::note_frame();
            mgpu::mvec_census::note_frame();   // R253
            const unsigned long long depth11 = mgpu::probe::depth_source();
            mgpu::gpu1::ui_set_tap_state(mgpu::probe::tap_state());
            mgpu::gpu1::ui_set_game_fx_absent(false);
            const reshade::api::resource res11 = dev->get_resource_from_view(rtv);
            reshade::api::command_queue *q11 = runtime->get_command_queue();
            reshade::api::command_list *icl = (q11 != nullptr) ? q11->get_immediate_command_list() : nullptr;
            // R254: the tap. The census's candidate for THIS frame goes to the
            // producer through the same entry the calibrator feeds on a
            // contract title; a frame with no bound target feeds nothing and
            // the producer's absent/hold logic reads it as "no vectors".
            // R278d: the learning turned the tap on at arm (D3D11: one atomic load per frame when off).
            if (!mgpu::mvec_census::tap_on() && mgpu::gpu1::mvec_tap_live() != 0) mgpu::mvec_census::tap_enable_live();
            if (icl != nullptr && mgpu::mvec_census::tap_on())
            {
                unsigned tw = 0, th = 0, tf = 0; unsigned long long fb = 0, ft = 0;
                const unsigned long long tap = mgpu::mvec_census::tap_candidate(&tw, &th, &tf, &fb, &ft);
                static unsigned long long s_tap_said = 0;
                if (tap != 0)
                {
                    if (s_tap_said != tap)
                    {
                        s_tap_said = tap;
                        char tl[300];
                        snprintf(tl, sizeof tl,
                                 "[MGPU][R254] MVEC TAP: feeding the game's target 0x%016llX %ux%u (format %u) to the "
                                 "producer - bound in %llu of %llu frames so far. Vectors from here on are the game's own.",
                                 tap, tw, th, tf, fb, ft);
                        mgpu::diag::info(tl);
                    }
                    mgpu::dx11producer::on_mvec(
                        reinterpret_cast<void *>(static_cast<uintptr_t>(icl->get_native())),
                        reinterpret_cast<void *>(static_cast<uintptr_t>(tap)));
                }
            }
            if (res11.handle != 0 && icl != nullptr)
                mgpu::dx11producer::on_finish_effects(
                    reinterpret_cast<void *>(static_cast<uintptr_t>(icl->get_native())),
                    reinterpret_cast<void *>(static_cast<uintptr_t>(res11.handle)),
                    reinterpret_cast<void *>(static_cast<uintptr_t>(depth11)));
        }
        return;
    }

    // P1.6. Which runtime is this? The same LUID comparison on_destroy_device
    // already makes. Log-only and one-shot per side; nothing below changes
    // behaviour, and the adapter filtering that actually gates the capture and
    // stream paths still happens inside gpu1_context where the game's LUID
    // lives. Placed here rather than at stream arm on purpose: the preset is
    // painting frames from the moment the runtime exists, which is long before
    // anything is armed, so the record has to start there too.
    {
        static preset_probe game_probe, bridge_probe;
        mgpu::adapter::selection_result sel;
        mgpu::adapter::get_selection(sel);
        if (sel.game_luid_known && dev->get_api() == reshade::api::device_api::d3d12)
        {
            if (auto *dev12 = reinterpret_cast<ID3D12Device *>(dev->get_native()))
            {
                const LUID luid = dev12->GetAdapterLuid();
                const bool is_game = (luid.LowPart == sel.game_luid.LowPart &&
                                      luid.HighPart == sel.game_luid.HighPart);
                log_preset_once(runtime, is_game ? "GAME" : "BRIDGE",
                                is_game ? game_probe : bridge_probe);
                // P9.1. The probe's frame tick and its periodic dump. Placed
                // here because this is the one spot that already knows which
                // runtime it is on, and the probe counts the GAME's frames -
                // the bridge runtime presents on its own schedule and counting
                // both would make the ns/frame figure meaningless.
                // P11.0 (R48). note_effects FIRST: it only stores the
                // runtime pointer, and dump() - which note_frame may call on
                // this very line - is what enumerates through it. Reversed,
                // the first dump of the process would have no runtime and the
                // semantic lane would report NOT RUN for one window.
                if (is_game)
                {
                    rt_is_game = true;
                    g_game_fx_game.store(true, std::memory_order_relaxed);   // HP1
                    mgpu::probe::note_effects(runtime, cmd_list);
                    mgpu::probe::note_frame();
                    mgpu::hudprobe::note_frame(runtime, cmd_list);   // HUD1
                    // R101. Same tick, same runtime, same reason: the tap's
                    // ns/frame figure has to be against the GAME's frames.
                    mgpu::calibrator::note_frame();

                    // ---- R103: HAND THE TRANSPORT THE GAME'S OWN HANDLE ----
                    //
                    // Only when the calibrator actually has one. read()
                    // returns false until something has been captured, and
                    // KEY_MVEC is only set when the Get succeeded, so a title
                    // where the calibrator never resolved falls through to the
                    // barrier probe's pick with no branch of its own.
                    //
                    // Calib=0 is the off switch: no calibrator, no table, no
                    // override, and this build behaves exactly like R99.
                    {
                        mgpu::calibrator::table ct;
                        if (mgpu::calibrator::read(ct) &&
                            (ct.have & mgpu::calibrator::KEY_MVEC) != 0u)
                            mgpu::probe::set_mvec_override(ct.mvec);
                    }
                }
            }
        }
    }

    // ---- R160: RE-LATCH THIS RUNTIME'S IDENTITY, EVERY FRAME ----
    //
    // MEASURED, The Blood of Dawnwalker 2026-09-17: the global overlay key
    // worked repeatedly BEFORE the stream armed and never again after. The log
    // says why in one line -
    //
    //   [P4.0] stream REQUESTED
    //   Recreated runtime environment on runtime ...22E0 ('ReShade2.ini')
    //   [P5.0] the bridge window is now showing the NEURAL OUTPUT
    //
    // - the bridge's effect runtime is RECREATED at arm. R158 got its runtime
    // pointers from init_effect_runtime and cleared them on
    // destroy_effect_runtime, so the destroy half fired, the pointer went
    // null, and the mirror hit its "both runtimes must be known" guard for the
    // rest of the session. Silently, because nothing logged it.
    //
    // THE LESSON IS THE ONE THIS FILE KEEPS RELEARNING: do not hold state that
    // depends on a lifecycle event firing in pairs. This handler already knows
    // which runtime it is on, it runs every frame, and a runtime that is
    // running effects is a runtime that is alive - so identity is re-asserted
    // here from a fact rather than remembered from an event. A destroy and
    // recreate now repairs itself on the next frame the runtime draws, whether
    // or not init_effect_runtime fires. init_effect_runtime is KEPT because it
    // is the only thing that names a runtime which never runs effects at all
    // (R138's case); it is now the optimisation and this is the source of
    // truth, which is the correct way round.
    {
        std::atomic<void *> &slot = rt_is_game ? g_rt_game : g_rt_bridge;
        if (slot.load(std::memory_order_relaxed) != (void *)runtime)
            slot.store(runtime, std::memory_order_relaxed);
    }

    // R166. THE APPLY THAT USED TO BE HERE HAS MOVED TO on_present, and this
    // note is so nobody moves it back. This event does not arrive on a runtime
    // with no enabled technique, which is exactly the bridge runtime's normal
    // state - measured as "0 of 1 techniques ENABLED" on every title so far.
    // The identity re-latch above stays here, because a runtime running
    // effects is the only cheap PROOF that a pointer is live.

    // The resource behind the view, not the view: the copy source has to be
    // the texture. Adapter filtering happens inside gpu1_context, which is
    // where the game's LUID already lives.
    const reshade::api::resource res = dev->get_resource_from_view(rtv);
    if (res.handle == 0) return;

    // P2.0: the game's immediate queue. effect_runtime declares
    // `virtual command_queue *get_command_queue() = 0;` - it is the queue
    // ReShade itself submits the list above on, which is exactly the queue our
    // copies will be executed on, and therefore the only queue a signal placed
    // behind them can be ordered against. A null queue is not fatal: the
    // capture path falls back to the P1.5 frame counter and says so.
    reshade::api::command_queue *q = runtime->get_command_queue();
    void *q_native = (q != nullptr)
                       ? reinterpret_cast<void *>(static_cast<uintptr_t>(q->get_native()))
                       : nullptr;

    mgpu::gpu1::capture_on_finish_effects(
        reinterpret_cast<void *>(runtime),
        reinterpret_cast<void *>(static_cast<uintptr_t>(cmd_list->get_native())),
        q_native,
        static_cast<unsigned long long>(res.handle));

    // P4.0 rides the same event. Both paths are inert until requested and are
    // independent by construction, so neither can leave the other half-armed.
    //
    // ---- R63: THE DEPTH TRANSITION IS ISSUED HERE, NOT IN gpu1_context ----
    //
    // Two reasons, and the second is the real one.
    //
    // 1. gpu1_context holds no ReShade types, by a design rule older than this
    //    milestone, and ReShade's barrier is a ReShade type.
    // 2. R56 proved that RESHADE'S OWN MAPPING of shader_resource is the
    //    correct transition for a resource ReShade owns - 1080 copies, no
    //    device loss, on a rig with no debug layer to catch a wrong one.
    //    P10.3 already spent a device guessing a raw D3D12 state for a
    //    resource this project did not create. This does not guess.
    //
    // The colour copy inside stream_on_finish_effects transitions the game's
    // own back buffer and stays raw D3D12. The two are different cases and are
    // deliberately not written the same way.
    //
    // Barrier, record, barrier back - all on one list, in order. A handle of 0
    // means ReShade has no depth this frame, and then nothing at all is issued.
    unsigned long long depth_h = rt_is_game ? mgpu::probe::depth_source() : 0ull;

    // R145. The idle screen's copy of the tap state, refreshed from the value
    // depth_source() has just maintained. GAME runtime only - the bridge
    // runtime has no depth to tap and its tap state is not a fault. An int
    // read and a relaxed store; tech_scan's own cost is throttled to one
    // enumeration every 300 frames and is unchanged by this.
    if (rt_is_game) mgpu::gpu1::ui_set_tap_state(mgpu::probe::tap_state());

    // R149. This handler running AT ALL, on the game's runtime, is proof that
    // the game's effect runtime runs effects - which is the exact claim
    // ui_set_game_fx_absent makes. Clear it here rather than trusting the
    // 600-present threshold to have been right: a slow first compile can cross
    // that threshold on a run that is about to work perfectly.
    if (rt_is_game) mgpu::gpu1::ui_set_game_fx_absent(false);

    // ---- R139: THE ENGINE'S OWN DEPTH, BESIDE THE ONE WE USE ----
    //
    // Depth today comes from ONE route and it is the fragile one: an effect's
    // output texture, MGPU_DepthOutTex, which exists only if the game's
    // ReShade runtime loaded effects, compiled the tap, enabled its technique,
    // raised finish_effects, and had ReShade's own generic-depth heuristic
    // pick something sensible to feed it. Six links we do not control, and the
    // issue 15 reporter breaks at the first one - see R138.
    //
    // The engine, meanwhile, HANDS NGX ITS DEPTH BY POINTER on every DLSS
    // evaluate, and the calibrator has been capturing it all along: the
    // [R101] line prints it as "THE GAME'S OWN TABLE: ... depth=0x...". That
    // is a declaration rather than a guess, and it is the same shape as the
    // R103 route that solved the velocity address.
    //
    // THIS LINE COPIES NOTHING AND CHANGES NOTHING. It exists to answer the
    // one question the transport work depends on: IS THE ENGINE'S DECLARED
    // DEPTH THE SAME RESOURCE THE TAP HAS BEEN GIVING US?
    //
    //   SAME  - an evaluate-time route can reuse the depth slot exactly as the
    //           arm already sized it, and lands outside the ring entirely.
    //   NOT   - the slot is sized at arm from the tap's extent and format, so
    //           the size guard in the copy path would reject every frame, and
    //           making the route work means changing what the ARM sizes from.
    //           That is ring work and it is not a hotfix.
    //
    // Said once, and again whenever either side changes, so a resolution
    // change or a re-resolve is visible rather than averaged away.
    if (rt_is_game)
    {
        static unsigned long long said_tap = ~0ull, said_tbl = ~0ull;
        mgpu::calibrator::table ct{};
        const bool have_tbl = mgpu::calibrator::read(ct);
        const unsigned long long tbl = have_tbl ? ct.depth : 0ull;
        const bool changed = (tbl != said_tbl || depth_h != said_tap);

        // ---- R188: RATE LIMIT. MEASURED 2026-09-20 ----
        //
        // "Said once, and again whenever either side changes" was written for a
        // title that changes it rarely. Starfield changes the declared depth
        // pointer about 27 TIMES A SECOND: one 11-minute capture is 17,703
        // R139 lines out of 20,699 - 86% of the log is this one line. On a 4K
        // rig with more transitions it is worse, and a log a tester cannot
        // read is a log that does not come back.
        //
        // The full line still fires for the FIRST FEW changes, because the
        // first ones are the informative ones - they say whether the tap and
        // the engine's declared depth are the same resource at all. After that
        // it collapses to a count, carried on the periodic line below, which
        // is the same information at 1% of the volume.
        //
        // NOT a filter on the CONDITION - the comparison is unchanged and
        // every change is still counted. Only the printing is limited.
        static unsigned long long r139_changes = 0ull;
        static unsigned long long r139_said = 0ull;
        static unsigned long long r139_last_report_ms = 0ull;
        const unsigned long long R139_FULL_LINES = 6ull;
        const unsigned long long R139_REPORT_MS  = 30000ull;

        if (changed) ++r139_changes;

        if (changed && r139_said >= R139_FULL_LINES)
        {
            said_tbl = tbl; said_tap = depth_h;
            const unsigned long long now139 = GetTickCount64();
            if (r139_last_report_ms == 0ull) r139_last_report_ms = now139;
            else if (now139 - r139_last_report_ms >= R139_REPORT_MS)
            {
                r139_last_report_ms = now139;
                char p139[700];
                snprintf(p139, sizeof p139,
                         "[MGPU][R188] DEPTH SOURCE CHURN: the declared depth pointer has changed "
                         "%llu time(s) this run - currently tap 0x%llx | table 0x%llx | SAME: %s. "
                         "The full [R139] line is printed for the first %llu changes and then "
                         "collapsed to this one, because on a title that rotates depth buffers "
                         "every frame it was 86%% of the log. THE COUNT IS COMPLETE; only the "
                         "printing is limited. A count in the thousands is NORMAL on such a "
                         "title and is not a fault - what matters is the SAME answer above.",
                         r139_changes, depth_h, tbl,
                         (have_tbl && tbl != 0ull && tbl == depth_h) ? "YES" : "NO",
                         R139_FULL_LINES);
                mgpu::diag::info(p139);
            }
        }
        else if (changed)
        {
            ++r139_said;
            said_tbl = tbl; said_tap = depth_h;
            char d139[1400];
            snprintf(d139, sizeof d139,
                     "[MGPU][R139] DEPTH SOURCES: tap MGPU_DepthOutTex -> 0x%llx | game's own "
                     "NGX table depth -> 0x%llx | SAME RESOURCE: %s. WHY THIS LINE EXISTS: the "
                     "tap is the only route depth has, and it needs the game's ReShade runtime "
                     "to have loaded effects at all - which is exactly what fails on some "
                     "installs (see R138). The engine declares its depth to NGX on every "
                     "evaluate and the calibrator already reads it. SAME means an evaluate-time "
                     "depth route can reuse the slot as the arm already sized it. DIFFERENT "
                     "means the arm would have to be sized from the table instead, which is "
                     "transport work rather than a fallback. A table depth of 0 means this "
                     "title created no DLSS feature this run, so there is no declaration to "
                     "read and the tap is the only route available here.",
                     depth_h, tbl,
                     (tbl != 0ull && tbl == depth_h) ? "yes"
                         : (tbl == 0ull ? "no table" : "NO"));
            mgpu::diag::info(d139);
        }
    }

    const reshade::api::resource depth_res = { depth_h };

    // HP1: the present event already fed this frame (HookPoint=2, or the auto
    // fallback's hand-over frame) - feeding it again would put the same game
    // frame in the ring twice. Everything else here still runs.
    const bool hp_skip = rt_is_game &&
        (hook_point() == 2 || g_hp_fed.exchange(false, std::memory_order_relaxed));

    if (depth_h != 0 && !hp_skip)
        cmd_list->barrier(depth_res, reshade::api::resource_usage::shader_resource,
                                     reshade::api::resource_usage::copy_source);

    // ---- R78: the velocity buffer, for the ARM ONLY ----
    //
    // No barrier and no copy here, and that is the difference from depth. By
    // the time this event fires the velocity target has been bound as a render
    // target again and holds whatever the engine last drew into it - the frame
    // it described is gone. Its per-frame copy is issued mid-frame from
    // mgpu_mvec_transport_hook above; all this handle does is let the arm size
    // the slot's MVec region from the real resource. Zero until the probe has
    // published one, which holds the arm - see stream_on_finish_effects.
    const unsigned long long mvec_h = rt_is_game ? mgpu::probe::mvec_source() : 0ull;

    // R277: the D3D12 tap, off unless MVecTap=1/2 (read once at the game chain's
    // init). Copies the census candidate here when no barrier delivered it this
    // frame. See probe.cpp tap_finish_effects for the state assumption.
    // R278b: the key, or the mode the first-launch learning turned on at arm.
    // R280: the virtual velocity target's extraction for this frame (D3D12, game
    // runtime only; a no-op unless the module armed at the chain's init). BEFORE
    // the tap: the target must hold this frame's x,y, in shader_resource, when
    // the tap copies it.
    if (rt_is_game && dev->get_api() == reshade::api::device_api::d3d12)
        mgpu::mvec_extract::on_finish_effects(cmd_list, q);
    int tap_mode = (g_mvec_tap12 != 0) ? g_mvec_tap12 : mgpu::gpu1::mvec_tap_live();
    if (hook_point() == 2) tap_mode = 0;   // HP1: the frame was fed at present; a tap copy now would land in the next one
    // R280o (Fable's ladder; SF-R1 vs SF-R2): the tap is the last rung. Once the evaluate
    // route has delivered (R118: the calibrator copies the vectors the game hands DLSS, at
    // the DLSS pass), the tap yields for the rest of the session - one route at a time
    // (R106b), and no end-of-frame copy with an assumed state on top of the right one.
    // Latched rather than per frame: the evaluate route is absent in menus, and a tap that
    // came back there would copy at the wrong moment and flip the source in and out.
    // A title whose evaluate route never delivers (RE4, no table) taps exactly as before.
    // R289 (0.3.1): the same ladder with the game's own route as a rung too - on a
    // D3D12 title with an NGX contract, copies not made by the tap that landed are the
    // title's own vectors arriving. Latched like R280o. Titles without a contract
    // (no DLSS, non-NVIDIA game card) keep the tap exactly as in 0.3.0.
    const int r289_route = (rt_is_game && tap_mode != 0 && !g_r280o_eval_yield) ? mgpu::gpu1::own_route_delivered() : 0;
    if (rt_is_game && tap_mode != 0 && (g_r280o_eval_yield || r289_route != 0))
    {
        if (!g_r280o_eval_yield)
        {
            g_r280o_eval_yield = true;
            if (r289_route == 1)
                mgpu::diag::info("[MGPU][R280o] the evaluate route has delivered this title's own vectors: the R277 tap "
                                 "yields to it for the rest of this session (one route at a time, R106b).");
            else
                mgpu::diag::info("[MGPU][R289] the game's NGX contract is seen and its own route (not the tap) has delivered "
                                 "this title's vectors: the R277 tap yields to it for the rest of this session (one route "
                                 "at a time, R106b).");
        }
        tap_mode = 0;
    }
    if (rt_is_game && tap_mode != 0)
    {
        mgpu::gpu1::tap_copy_scope(true);    // R280o: copies made inside this call are the tap's, counted apart
        mgpu::probe::tap_finish_effects(cmd_list, tap_mode);
        mgpu::gpu1::tap_copy_scope(false);   // R280o
        mgpu::gpu1::set_mvec_eligible_count(mgpu::probe::mvec_eligible_count());   // R278
        // R278f: the probe's neighbours to gpu1, and gpu1's live switch to the probe.
        mgpu::gpu1::set_mvec_neighbours(mgpu::probe::mvec_pick_index(), mgpu::probe::mvec_next_same(), mgpu::probe::mvec_next_class());
        mgpu::probe::mvec_pick_lock(mgpu::gpu1::stream_producing());   // R278f-r
        const int req = mgpu::gpu1::mvec_candidate_request();
        if (req >= 0 && req != mgpu::probe::mvec_pick_index()) mgpu::probe::mvec_pick_live(req);
    }

    if (hp_skip) return;   // HP1

    mgpu::gpu1::stream_on_finish_effects(
        reinterpret_cast<void *>(static_cast<uintptr_t>(cmd_list->get_native())),
        q_native,
        static_cast<unsigned long long>(res.handle),
        depth_h,
        mvec_h);

    if (depth_h != 0)
        cmd_list->barrier(depth_res, reshade::api::resource_usage::copy_source,
                                     reshade::api::resource_usage::shader_resource);
}

// R227/R228: the DX11 transport probe lives on the game chain it was built on;
// release it when THAT chain goes (the bridge's own chain is resized at arm).
static void on_destroy_swapchain(reshade::api::swapchain *swapchain, bool resize)
{
    // EX1 (IN90): game chains tracked by identity; then evaluate. XT2: a dying
    // chain still holds its queue, which holds the device (ReShade 6.8).
    if (swapchain != nullptr && ex_is_game_device(swapchain->get_device()))
    {
        if (swapchain->get_device()->get_api() == reshade::api::device_api::d3d12)
            mgpu::calibrator::xt2_read_if_device(
                reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_device()->get_native())));
        mgpu::gpu1::ex_note_chain(reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())),
                                  swapchain->get_hwnd(), false, resize);
    }
    if (swapchain != nullptr)   // XT1 (IN85): log only
        mgpu::gpu1::exit_trace(resize ? "destroy_swapchain (resize)" : "destroy_swapchain",
                               reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())), true,
                               swapchain->get_hwnd());
    if (swapchain != nullptr && mgpu::gamepresent::on())   // GP1: only acts on the chain it attached to
        mgpu::gamepresent::detach(reinterpret_cast<IUnknown *>(static_cast<uintptr_t>(swapchain->get_native())));
    if (mgpu::dx11probe::on() && swapchain != nullptr &&
        mgpu::dx11probe::is_chain(reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native()))))
        mgpu::dx11probe::shutdown();
    ex_evaluate(false);   // EX1 (IN90)
}

// T3 instrumentation: in a clean run, no destroy_device with the game's
// LUID appears while the game is running (acceptance). Every line carries
// the device's LUID, so a removal names whose device it was. When the
// destroyed device is the game's, ReShade uninit is imminent: signal the
// bridge thread to begin its orderly teardown (signal only - see
// worker::stop for why nothing here waits).
static void on_destroy_device(reshade::api::device *device)
{
    if (device != nullptr && device->get_api() == reshade::api::device_api::d3d12)   // XT1 (IN85): log only
        mgpu::gpu1::exit_trace("destroy_device", reinterpret_cast<void *>(static_cast<uintptr_t>(device->get_native())),
                               true, nullptr);
    if (device != nullptr) mgpu::calibrator::xt2_forget_device(device);   // XT2 (IN88)
    mgpu::adapter::log_device_luid("destroy_device", device);
    // R227: the D3D11 game device going away is the DX11 producer's teardown
    // point, mirroring the D3D12 game-device teardown below: the stream
    // first (its drain uses our queue and fences), then the producer.
    if (device != nullptr && device->get_api() == reshade::api::device_api::d3d11 &&
        mgpu::dx11producer::on() &&
        mgpu::dx11producer::is_game_device(
            reinterpret_cast<void *>(static_cast<uintptr_t>(device->get_native()))))
    {
        mgpu::diag::info("[MGPU][T3] D3D11 game device released - signaling bridge thread "
                         "teardown (final log lines are best effort)");
        mgpu::gpu1::stream_shutdown();
        mgpu::worker::stop();
        mgpu::dx11producer::shutdown();
        mgpu::mvec_census::shutdown();   // R253: unregisters its events; nothing of its own on the device
        mgpu::tex_census::shutdown();    // R279: the instrument's events, if on
        mgpu::mvec_extract::shutdown();  // R280: releases its objects, writes MVecExtract if decided
        return;
    }

    mgpu::adapter::selection_result sel;
    mgpu::adapter::get_selection(sel);
    if (sel.game_luid_known && device != nullptr &&
        device->get_api() == reshade::api::device_api::d3d12)
    {
        if (auto *dev12 = reinterpret_cast<ID3D12Device *>(device->get_native()))
        {
            const LUID luid = dev12->GetAdapterLuid();
            if (luid.LowPart == sel.game_luid.LowPart &&
                luid.HighPart == sel.game_luid.HighPart)
            {
                mgpu::diag::info("[MGPU][T3] game device released - signaling bridge thread "
                                 "teardown (final log lines are best effort)");

                // ---- V17: CLOSE THE NGX SESSION HERE TOO ----
                //
                // stream_shutdown() already runs in the bridge thread's
                // ordered teardown. That teardown only happens if the bridge
                // loop unwinds cleanly, and NOT closing the NGX session is the
                // fault that poisons the NEXT LAUNCH of the game - five clean
                // launches followed by one crash is what a cleanup that
                // usually runs looks like.
                //
                // This event is the earliest and most reliable notice we get
                // that the game's device is going. Calling here means the
                // session is closed on paths where the bridge thread never
                // gets to its teardown at all.
                //
                // SAFE TO CALL TWICE: stream_shutdown clears the pointers it
                // uses and returns early when there is nothing left, so the
                // ordered teardown finding it already done is the normal case
                // rather than an error.
                mgpu::gpu1::stream_shutdown();

                mgpu::worker::stop();
                mgpu::tex_census::shutdown();    // R279: the instrument's events, if on (D3D12 game device)
                mgpu::mvec_extract::shutdown();  // R280 (D3D12 game device)
            }
        }
    }
}

#if defined(MGPU_HAVE_IMGUI)
// SU1 (IN95): one line in ReShade's own fps-counter box ("OSD" widget - ReShade
// draws it inside that window, same corner, under the fps line), on the GAME's
// runtime only, while the bridge is starting. ReShade pops the counter's colour
// and size before add-on widgets, so they are pushed again from ReShade.ini
// (ColFPSText, FPSScale, FPSPosition - read once a second, not every frame).
static void draw_mgpu_osd(reshade::api::effect_runtime *rt)
{
    if (rt == nullptr || (void *)rt != g_rt_game.load(std::memory_order_relaxed)) return;
    char t[160];
    if (!mgpu::gpu1::startup_hud_text(t, sizeof t)) return;
    static float col[4] = { 1.0f, 1.0f, 0.784314f, 1.0f };
    static float scale = 1.0f;
    static int pos = 1;
    static unsigned long long read_ms = 0;
    const unsigned long long now = GetTickCount64();
    if (now - read_ms > 1000ull)
    {
        read_ms = now;
        char v[96] = {}; size_t vn = sizeof v;
        if (reshade::get_config_value(rt, "STYLE", "ColFPSText", v, &vn))
        {
            float c[4] = { col[0], col[1], col[2], col[3] };
            if (sscanf_s(v, "%f,%f,%f,%f", &c[0], &c[1], &c[2], &c[3]) >= 3)
            {
                for (int i = 0; i < 4; ++i) col[i] = c[i];
                if (col[3] <= 0.0f) col[3] = 1.0f;   // as ReShade does
            }
        }
        float sc = scale;
        if (reshade::get_config_value(rt, "STYLE", "FPSScale", sc) && sc > 0.1f && sc < 10.0f) scale = sc;
        int p = pos;
        if (reshade::get_config_value(rt, "OVERLAY", "FPSPosition", p) && p >= 0 && p <= 3) pos = p;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(col[0], col[1], col[2], col[3]));
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * scale);
    if (pos % 2)   // right-aligned like ReShade's own lines
    {
        const float w = ImGui::GetContentRegionAvail().x;
        const float tw = ImGui::CalcTextSize(t).x;
        if (w > tw) ImGui::SetCursorPosX(w - tw + ImGui::GetStyle().ItemSpacing.x);
    }
    ImGui::TextUnformatted(t);
    ImGui::PopFont();
    ImGui::PopStyleColor();
}

#endif

BOOL APIENTRY DllMain(HMODULE hModule, DWORD fdwReason, LPVOID lpReserved)
{
    switch (fdwReason)
    {
    case DLL_PROCESS_ATTACH:
        // T4 (exception 1): capture our own HMODULE before anything else.
        // Set unconditionally (even if registration is refused below) so
        // the accessor is never null in a loaded module.
        g_module = hModule;
        if (!reshade::register_addon(hModule))
        {
            // ReShade absent (e.g. an add-on-disabled build) or add-on
            // API version mismatch. No log path is guaranteed here - we
            // were refused - and returning FALSE from DllMain would
            // terminate the game process. One DebugView line, then load:
            //   [MGPU][T1] missing + this line present -> registration refused
            //   [MGPU][T1] missing + this line absent  -> add-on file not found
            // (see README, "Reading the log")
            OutputDebugStringA("[MGPU][T1] register_addon failed");
            break;
        }
        reshade::log::message(reshade::log::level::info,
            "[MGPU][T1] Atomic MGPU Bridge add-on registered - stock ReShade, add-on API version "
            MGPU_STR(RESHADE_API_VERSION));
        rs3_stop_runtime_sync();   // RS3
        // SLT3: must be in place before the engine resolves Streamline, so it
        // runs here. Does nothing unless mgpu.ini says SLTags=3.
        mgpu::sltags::early_install(hModule);
        // CR1: name whatever crashes the game. SO2: also opens mgpu\\crash.txt for appending and reads
        // SteamOverlayGuard from mgpu.ini (plain file calls; nothing that loads a DLL).
        mgpu::crashlog::install(hModule);
        mgpu::crashlog::announce();
        // T2: per-event logging, provisional LUID capture, one-time table
        // enumeration; the selection itself is deferred to the
        // swapchain-derived game LUID.
        {
            // R141. Before anything else this add-on says, say what it is.
            char v[420];
            snprintf(v, sizeof v,
                     "[MGPU][R141] Atomic MGPU Bridge %s | source " MGPU_SOURCE_TAG " | " MGPU_FLAVOUR " build | built %s %s | add-on API 20. IDENTIFY EVERY "
                     "LOG BY THIS LINE. ReShade's own 'Registered add-on' line carries "
                     "v0.0.0.0 because that field has never been filled in, which is why "
                     "reports have had to quote the file size in bytes instead. If this line "
                     "is absent it is an older build.",
                     MGPU_VERSION_STR, __DATE__, __TIME__);
            mgpu::diag::info(v);
        }
        reshade::register_event<reshade::addon_event::init_device>(on_init_device);
        reshade::register_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
        // PP1: PanelOverPicture reads its key once and registers its
        // reshade_overlay event unless mgpu.ini says PanelOverPicture=0 (PO1, live_panel.cpp).
        mgpu::live_panel::attach(hModule);
        reshade::register_event<reshade::addon_event::destroy_swapchain>(on_destroy_swapchain);   // D1
        reshade::register_event<reshade::addon_event::set_fullscreen_state>(on_set_fullscreen_state);   // R241d observe / R242 refuse
        reshade::register_event<reshade::addon_event::create_swapchain>(on_create_swapchain);           // R242
        // T3: device lifecycle instrumentation + teardown trigger.
        reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
        reshade::register_event<reshade::addon_event::destroy_command_queue>(on_destroy_command_queue);   // XT1
        // P1.5: capture one real frame. Registered last because it is the only
        // subscription that acts on the game's own command list.
        reshade::register_event<reshade::addon_event::reshade_finish_effects>(
            on_reshade_finish_effects);
        // L3: see stream_on_present. Registered unconditionally; the add-on
        // side decides whether to act on it, so the ini can turn the behaviour
        // on and off without a rebuild.
        reshade::register_event<reshade::addon_event::present>(on_present);
        // V65: the bridge steps aside while the game's overlay is open.
        reshade::register_event<reshade::addon_event::reshade_open_overlay>(
            on_reshade_open_overlay);
        // R158: which runtime is which, for the global overlay key. Registered
        // unconditionally and inert unless dcomp_explicit_off_single_display()
        // - these two only ever store and clear a pointer.
        reshade::register_event<reshade::addon_event::init_effect_runtime>(
            on_init_effect_runtime);
        reshade::register_event<reshade::addon_event::destroy_effect_runtime>(
            on_destroy_effect_runtime);
        // P9.1. NOT initialised here. The probe reads mgpu.ini, and file I/O
        // inside DllMain runs under the loader lock, where the CRT is entitled
        // to load a locale DLL and deadlock against the lock we are already
        // holding. It is initialised from on_init_swapchain instead, which is
        // on the game's render thread with the loader lock long released - the
        // same thread the probe's own register_event calls belong on anyway.
#if defined(MGPU_HAVE_IMGUI)
        reshade::register_overlay("Atomic MGPU Bridge", draw_mgpu_overlay);
        reshade::register_overlay("OSD", draw_mgpu_osd);   // SU1 (IN95): start-up stage in ReShade's fps box
        mgpu::live_panel::set_drawer(draw_mgpu_overlay);   // UX1
        mgpu::live_panel::set_po_closer(po_close_all);     // PO1: ESC
        mgpu::live_panel::set_po_shift(po_shift_home);     // PO2: Shift+Home
        mgpu::live_panel::set_po_tick(po_tick);            // PO4: Esc / switch back
        reshade::log::message(reshade::log::level::info,
            "[MGPU][P6.4] overlay panel registered - open the ReShade overlay (Home) over the "
            "BRIDGE window to get passes, the neural on/off and the intensity sliders. The "
            "intensity hotkeys (CTRL+ALT+F5 / F1 / F2 by default) still work and drive the same values.");
#else
        reshade::log::message(reshade::log::level::warning,
            "[MGPU][P7.1] NO OVERLAY PANEL IN THIS BUILD - imgui.h was not on the include path "
            "when this compiled, and reshade.hpp only wires up the ImGui function table when "
            "IMGUI_VERSION_NUM is defined ahead of it. Nothing else is affected: use the "
            "intensity hotkeys (CTRL+ALT+F5 / F1 / F2 by default), which drive exactly the same values. To get the "
            "panel, put ImGui 1.92.5's imgui.h and imconfig.h (tag 3912b3d, the commit ReShade "
            "18deaa52 pins at deps/imgui) somewhere on the include path. A target_include_"
            "directories line pointing at a directory that does not exist is silently ignored "
            "by CMake and __has_include then just says no, which is how this warning survives "
            "an edit to CMakeLists that looked correct.");
#endif
        break;

    case DLL_PROCESS_DETACH:
        // Both unload paths only signal the stop event and return.
        // DllMain runs under the loader lock, and a thread cannot finish
        // exiting without that lock (its exit dispatches
        // DLL_THREAD_DETACH to every loaded module): a join here would
        // deadlock, and a timed-out join would leave a live thread
        // pointing into a DLL that is about to unmap. The mutex is never
        // held across a wait (see worker::stop).
        //
        //   lpReserved != NULL: process exit. Windows terminated every
        //   other thread before this call; the bridge thread is dead and
        //   the OS reclaims its GPU objects. The signal is ceremonial.
        //   lpReserved == NULL: dynamic FreeLibrary (ReShade unloading
        //   us). The bridge thread is live; it tears down the GPU 1
        //   objects itself once it wakes (T4: window, class, device,
        //   adapter - in that order, on its own thread). API 20 has no
        //   reshade_unload event to drive the teardown from earlier, so if
        //   the FreeLibrary happens first the GPU 1 device is simply leaked
        //   - explicitly in scope at P0. A hang is not.
        // ---- V21: CLOSE THE NGX SESSION HERE TOO. LAST RESORT AND IT IS NEEDED. ----
        //
        // Measured 2026-09-13 on a CLEAN exit: ReShade goes
        //     Destroyed runtime environment -> Unregistered add-on -> Exiting
        // and NEVER RAISES destroy_device. So both of the other call sites -
        // on_destroy_device and the bridge thread's ordered teardown - are
        // hooked to events that did not happen, the NGX session stayed open,
        // and the NEXT launch of the game paid for it. That is the "open it
        // twice and it fixes itself" symptom.
        //
        // ONLY ON THE FreeLibrary PATH. lpReserved == NULL means ReShade is
        // unloading us while the process lives, which is when the device is
        // still valid and there is something to close. lpReserved != NULL is
        // process termination: every other thread is already dead, and calling
        // into a vendor DLL there is how DllMain rules get broken.
        //
        // Still under the loader lock, which is why this is the LAST of three
        // call sites rather than the first, and why stream_shutdown announces
        // every vendor call before making it. If the process dies here, the
        // log names which one.
        if (lpReserved == nullptr)
        {
            mgpu::mvec_extract::shutdown();   // R280c: the only teardown a clean exit reaches (V21); releases the module's objects
            mgpu::diag::info("[MGPU][T3] FreeLibrary unload - closing the NGX session from "
                             "DllMain, because ReShade does not always raise destroy_device "
                             "and an unclosed session poisons the next launch.");
            mgpu::gpu1::stream_shutdown(1000);   // REV: bounded under the loader lock
            // REV: threads cannot be joined here; at least make sure Windows
            // stops calling our low-level hook callbacks once this image is gone.
            mgpu::framewarp::emergency_unhook();
            mgpu::replay::emergency_unhook();
            mgpu::hotkeys::emergency_unhook();   // HK2
        }
#if defined(MGPU_HAVE_IMGUI)
        reshade::unregister_overlay("Atomic MGPU Bridge", draw_mgpu_overlay);
        reshade::unregister_overlay("OSD", draw_mgpu_osd);   // SU1
#endif
        // P9.1 before worker::stop: unregistering our events while the game
        // thread may still raise them is the one ordering that matters here,
        // and DllMain is single-threaded with respect to ReShade's dispatch.
        mgpu::hudprobe::stop();
        mgpu::probe::shutdown();
        mgpu::worker::stop();
        // R101c: PUT THE IMPORT SLOTS BACK BEFORE THIS DLL GOES AWAY.
        // ~150 modules hold pointers into this image. Unloading without
        // restoring them leaves every one of those slots aimed at unmapped
        // memory, and the next GetProcAddress anywhere in the process walks
        // into it. This is what stopped Dragon Sword launching.
        mgpu::calibrator::uninstall();
        mgpu::cursormap::uninstall();  // MC2: game's SetCursor import back before we unload
        mgpu::gpu1::sc_unzoom_now();   // SC9: never leave the desktop zoomed
        mgpu::crashlog::uninstall();   // CR1
        reshade::unregister_addon(hModule);
        break;
    }
    return TRUE;
}
