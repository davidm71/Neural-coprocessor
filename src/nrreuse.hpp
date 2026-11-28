#pragma once
// ---------------------------------------------------------------------------
// nrreuse.hpp - NE1: neural rendering on 1 of every N real frames
// (NrInterval, mgpu.ini and the panel; 1 = every frame = off).
//
// WHERE IT RUNS
//   In the neural stage's command list, on the neural card. On a NEURAL frame
//   keep() copies the finished neural output (before Color Strength) and that
//   frame's depth. On a REUSED frame the neural passes are not recorded at all;
//   warp() writes the output texture instead: the kept neural frame, moved to
//   where each pixel is now with this frame's motion vectors (scaled by the
//   game frames since the kept one - the same rule NR, SR and TC1 use), with a
//   Catmull-Rom fetch so the picture does not soften. Everything after - Color
//   Strength, the HUD, frame generation, the present - runs as on any frame.
//
// WHAT IT CHECKS
//   Per pixel: reprojected off-screen, or a depth mismatch with the kept
//   frame's depth (something that was hidden is now visible) -> that pixel is
//   taken from the CURRENT game frame instead (no neural look there for one
//   frame, but no smear). When most of the picture fails (a camera cut, a very
//   fast turn) the next frame is neural-rendered whatever the count says.
//   Which frames reuse at all: src/nr_interval.hpp (portable, tested).
//
// The log line [MGPU][NE1] every ~10 s: neural vs reused frames, why frames
// were not reused, the warp's GPU time and how much it had to fill.
// Holds no gpu1_context type: it is handed D3D12 objects and plain values.
// ---------------------------------------------------------------------------
#include <windows.h>
#include <d3d12.h>

#include "nr_interval.hpp"

namespace mgpu::nrreuse
{
// NrInterval, 1..3 (1 = neural every frame). Read from mgpu.ini on first use.
int  interval();
void set_interval(int n);   // live; asks for a fresh neural frame
// LR109 NE2: hold reused frames on the display thread until capture + the
// average neural-frame delay, so the real frames reach the screen evenly
// (ini NrPaceHold, default 1; does nothing at NrInterval=1). Live.
bool hold();
void set_hold(bool on);

// After a neural frame wrote `out`: keep a copy (and its depth) for reuse.
// true: the copy was recorded (the caller's controller may accept the frame).
struct keep_in
{
    ID3D12Device              *dev = nullptr;
    ID3D12GraphicsCommandList *cl  = nullptr;
    ID3D12Resource *out = nullptr;      // the neural output, UNORDERED_ACCESS on entry and exit
    ID3D12Resource *depth = nullptr;    // this frame's depth, NON_PIXEL_SHADER_RESOURCE, or null
    unsigned long long game_frame = 0;  // the game frame the output shows
};
bool keep(const keep_in &in);
// The kept copy is not to be used (a failed neural frame): kept_frame() is 0.
void drop();

// The game frame the kept copy shows (0 = nothing kept).
unsigned long long kept_frame();
// A kept copy matching `out` (size, format), and a warp pipeline that built.
bool ready(ID3D12Resource *out);
// Takes (and clears) a request for a fresh neural frame: a cut seen by the
// last warp, an interval change, NR resetting its own history.
bool take_fresh();
void ask_fresh();

// On a reused frame: write the warped kept frame into `out`.
struct warp_in
{
    ID3D12Device              *dev = nullptr;
    ID3D12GraphicsCommandList *cl  = nullptr;
    ID3D12CommandQueue        *q   = nullptr;   // timestamp frequency
    ID3D12Fence               *fence = nullptr; // signalled after this list ...
    unsigned long long         fence_value = 0; // ... with this value
    unsigned                   parity = 0;      // 0/1: descriptor set
    ID3D12Resource *out = nullptr;              // UNORDERED_ACCESS on entry and exit
    ID3D12Resource *cur = nullptr;              // this frame's game picture, NON_PIXEL_SHADER_RESOURCE (gap fill)
    ID3D12Resource *mv  = nullptr;              // NON_PIXEL_SHADER_RESOURCE
    DXGI_FORMAT     mv_fmt = DXGI_FORMAT_UNKNOWN;
    unsigned        mv_w = 0, mv_h = 0;
    float           mv_sx = 0.0f, mv_sy = 0.0f; // MV -> MV-texture pixels, sign and elapsed frames applied
    ID3D12Resource *depth = nullptr;            // NON_PIXEL_SHADER_RESOURCE, or null
    bool            d_inverted = false;
};
// false: nothing was written (the caller falls back). Also false - never a
// wait - if the descriptor set of this parity may still be read by an earlier
// list (nr_interval::set_free); the neural stage's one-list-in-flight rule
// makes that impossible, and the log says so once if it ever happens.
bool warp(const warp_in &in);

// Bookkeeping for the log: one call per real frame the stage processed.
void note(mgpu::nr_interval::why w);

// From stream_release, when the GPU no longer uses the stream's resources.
void release();

struct stats
{
    bool  active = false, failed = false;
    int   interval = 1;
    float gpu_ms = 0.0f;                         // mean warp GPU time
    float rej_off = 0.0f, rej_depth = 0.0f;      // % of reused pixels filled from the game frame
    float reused_pct = 0.0f;                     // % of processed frames that were reused
    unsigned long long neural = 0, reused = 0;   // this run
    unsigned cuts = 0;
};
stats snapshot();
}
