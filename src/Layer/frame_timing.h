// Where one stereo frame's time goes, on Unity's render thread (QueryPerformanceCounter) and on
// the GPU (Direct3D 11 timestamps, gpu_timing.h). The plugin marks fixed points of its frame with
// render events; a frame runs from one stereo submit to the next, and each mark starts a segment
// that lasts until the next mark seen in that frame. The segments therefore add up to the whole
// frame, and a missing mark (no monitor mirror, say) just lengthens the segment before it.
#pragma once

#include <atomic>
#include <cstdint>

// The marks in the order the render thread meets them, starting at a stereo submit:
//   submit N -> game plugin's submit -> Unity's present -> main thread starts frame N+1 ->
//   left eye -> right eye -> rest of Unity's rendering -> our submit work -> monitor mirror -> submit N+1
enum TimingPoint : int {
    kFrameStart = 0,  // the stereo submit (LS3D_Stats.submits): the game plugin's events follow
    kGogglesEnd,      // the game plugin's PrepareSource/SubmitFrame are done (copy, xrEndFrame)
    kPresentBegin,    // right before Unity's present (PostLateUpdate.PresentAfterDraw)
    kPresentEnd,      // right after it
    kUpdateBegin,     // the main thread finished waiting for that present and starts the next frame
    kEyesBegin,       // the eye pass starts (left eye)
    kEyesMid,         // between the eyes
    kEyesEnd,         // both eyes done
    kSubmitBegin,     // the plugin's submit work starts (eye images, side-by-side copies)
    kMirrorBegin,     // the left eye is blitted to the monitor...
    kMirrorEnd,       // ...done
    kFrameEnd,        // the next stereo submit
    kPointCount
};

// Segment i runs from mark i to the next mark of the frame.
const int kSegmentCount = kFrameEnd;

// A frame this long is a pause (goggles off, loading), not a frame.
const int64_t kTimingPauseNs = 1000000000;

inline uint32_t PointBit(int point) { return 1u << point; }

// One frame's marks: a timestamp per point, in the clock's ticks.
struct FrameMarks {
    int64_t stamps[kPointCount] = {};
    uint32_t mask = 0;      // which points were marked
    bool repeated = false;  // a point was marked twice: the frame spans more than one submit interval

    void Clear() {
        mask = 0;
        repeated = false;
    }
    bool Has(int point) const { return (mask & PointBit(point)) != 0; }
    void Set(int point, int64_t stamp) {
        if (Has(point)) repeated = true;
        mask |= PointBit(point);
        stamps[point] = stamp;
    }
};

// Cumulative segment times of a set of frames.
struct SegmentTotals {
    std::atomic<uint64_t> frames;
    std::atomic<uint64_t> segmentNs[kSegmentCount];

    SegmentTotals() : frames(0) {
        for (std::atomic<uint64_t>& s : segmentNs) s.store(0, std::memory_order_relaxed);
    }
    void Add(const int64_t segments[kSegmentCount], double nsPerTick) {
        for (int s = 0; s < kSegmentCount; ++s) {
            segmentNs[s].fetch_add((uint64_t)((double)segments[s] * nsPerTick), std::memory_order_relaxed);
        }
        frames.fetch_add(1, std::memory_order_relaxed);
    }
};

// The frames added so far, and separately the slow ones among them: an average hides whether
// every frame is a little long or a few are a whole headset period late. Written by one thread
// (the render thread), read by the plugin on the main thread, so relaxed atomics are enough.
struct ChainTotals {
    SegmentTotals all;
    SegmentTotals slow;               // frames longer than the slow threshold given to AddFrame
    std::atomic<uint64_t> irregular;  // frames left out: marks out of order or repeated

    ChainTotals() : irregular(0) {}
};

// Adds a closed frame (kFrameStart and kFrameEnd marked) to totals; also to totals.slow when it
// took longer than slowNs (0: no threshold known yet). Marks out of order mean the frame didn't
// follow the expected sequence (e.g. a submit the game skipped), so its segments would be
// meaningless: it is counted as irregular instead.
inline void AddFrame(ChainTotals& totals, const FrameMarks& marks, double nsPerTick, int64_t slowNs) {
    if (!marks.Has(kFrameStart) || !marks.Has(kFrameEnd)) return;
    double frameNs = (double)(marks.stamps[kFrameEnd] - marks.stamps[kFrameStart]) * nsPerTick;
    if (frameNs >= (double)kTimingPauseNs) return;
    int64_t segments[kSegmentCount] = {};
    int from = kFrameStart;
    bool ordered = !marks.repeated;
    for (int point = kFrameStart + 1; ordered && point < kPointCount; ++point) {
        if (!marks.Has(point)) continue;
        int64_t length = marks.stamps[point] - marks.stamps[from];
        ordered = length >= 0;
        segments[from] += length;
        from = point;
    }
    if (!ordered) {
        totals.irregular.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    totals.all.Add(segments, nsPerTick);
    if (slowNs > 0 && frameNs > (double)slowNs) totals.slow.Add(segments, nsPerTick);
}
