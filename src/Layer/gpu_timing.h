// GPU time of each stereo frame's segments (frame_timing.h), from Direct3D 11 timestamp queries
// on the device of the game's OpenXR session.
//
// The queries are issued on Unity's render thread, inside the plugin's render events, so each
// timestamp lands in the GPU's command stream exactly where the plugin's mark is. Each frame has
// its own slot of queries (a timestamp-disjoint query around the frame plus one timestamp per
// mark) in a small ring; a slot's results are read a few frames later with D3D11's
// DONOTFLUSH, and skipped while the GPU hasn't delivered them, so nothing waits for the GPU.
//
// A GPU segment is the time between the GPU reaching two marks: it includes any time the GPU
// sat idle waiting for work in between, and time SteamVR's compositor took the GPU from the game.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "frame_timing.h"
#include "openxr_min.h"

enum class GpuQueryResult { NotReady, Disjoint, Ready };

// The Direct3D 11 calls GpuTimer makes, behind an interface so the tests can script results a
// real GPU only gives by chance (not ready yet, disjoint). Slots are 0..GpuTimer::kSlots-1.
class GpuQueries {
public:
    virtual ~GpuQueries() = default;
    virtual void BeginFrame(int slot) = 0;  // starts the slot's disjoint query
    virtual void Stamp(int slot, int point) = 0;
    virtual void EndFrame(int slot) = 0;    // ends the slot's disjoint query
    // On Ready, fills marks.stamps for every point in marks.mask and the timestamps' frequency.
    virtual GpuQueryResult TryRead(int slot, FrameMarks& marks, uint64_t* frequency) = 0;
};

struct GpuTotals {
    ChainTotals chain;
    std::atomic<uint64_t> disjoint{0};  // frames whose timestamps are unreliable (e.g. a GPU clock change)
    std::atomic<uint64_t> late{0};      // frames whose results hadn't arrived when their slot was needed again
};

// The ring of query slots. Render thread only.
class GpuTimer {
public:
    static const int kSlots = 4;  // Unity lets the GPU fall at most 2-3 frames behind on Direct3D 11

    GpuTimer(GpuQueries& queries, GpuTotals& totals) : queries_(queries), totals_(totals) {}

    // A stereo submit: ends the current frame's slot, reads whatever slots are ready, starts the
    // next. Frames read now that took longer than slowNs also count as slow (0: no threshold).
    void FrameBoundary(int64_t slowNs);
    // Any other mark of the current frame.
    void Mark(int point);

private:
    void Collect(int64_t slowNs);

    GpuQueries& queries_;
    GpuTotals& totals_;
    int current_ = -1;  // the open slot, -1 before the first submit
    FrameMarks marks_[kSlots];
    bool pending_[kSlots] = {};  // ended, results not read yet
};

// Timestamp queries on the device's immediate context (the one Unity's render thread uses), or
// nullptr with the reason in *why.
std::unique_ptr<GpuQueries> CreateD3D11Queries(ID3D11Device* device, std::string* why);

// The layer's GPU timing for the game's session.
namespace gpu_timing {

// Values of LS3D_Stats.gpuTimingState.
enum class State : int32_t { NoSession = 0, Running = 1, NotD3D11 = 2, Failed = 3 };

// The game created its session; next is XrSessionCreateInfo::next (holds the graphics binding).
void OnSessionCreated(XrSession session, const void* next);
void OnSessionDestroying(XrSession session);

// Render thread, from the plugin's timing events. slowNs: see GpuTimer::FrameBoundary.
void FrameBoundary(int64_t slowNs);
void Mark(int point);

State CurrentState();
const GpuTotals& Totals();

// One line for the layer status, or "" while it works or there is no session.
std::string Status();

}  // namespace gpu_timing
