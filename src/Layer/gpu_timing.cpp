// GPU timing of the stereo frame; see gpu_timing.h.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>

#include <cstdio>
#include <mutex>

#include "gpu_timing.h"

// ---- the ring ----

void GpuTimer::FrameBoundary(int64_t slowNs) {
    if (current_ >= 0) {
        queries_.Stamp(current_, kFrameEnd);
        marks_[current_].Set(kFrameEnd, 0);
        queries_.EndFrame(current_);
        pending_[current_] = true;
        Collect(slowNs);
    }
    int next = (current_ + 1) % kSlots;
    if (pending_[next]) {  // the GPU is further behind than the ring: give that frame up rather than wait
        totals_.late.fetch_add(1, std::memory_order_relaxed);
        pending_[next] = false;
    }
    current_ = next;
    marks_[next].Clear();
    queries_.BeginFrame(next);
    queries_.Stamp(next, kFrameStart);
    marks_[next].Set(kFrameStart, 0);
}

void GpuTimer::Mark(int point) {
    if (current_ < 0) return;
    queries_.Stamp(current_, point);
    marks_[current_].Set(point, 0);  // the GPU's timestamp replaces the 0 when the slot is read
}

// Oldest slot first. The GPU finishes frames in order, so once one isn't ready the later ones
// aren't either.
void GpuTimer::Collect(int64_t slowNs) {
    for (int i = 1; i <= kSlots; ++i) {
        int slot = (current_ + i) % kSlots;
        if (!pending_[slot]) continue;
        uint64_t frequency = 0;
        GpuQueryResult result = queries_.TryRead(slot, marks_[slot], &frequency);
        if (result == GpuQueryResult::NotReady) return;
        pending_[slot] = false;
        if (result == GpuQueryResult::Disjoint || frequency == 0) {
            totals_.disjoint.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        AddFrame(totals_.chain, marks_[slot], 1e9 / (double)frequency, slowNs);
    }
}

// ---- Direct3D 11 queries ----

namespace {

class D3D11Queries final : public GpuQueries {
public:
    explicit D3D11Queries(ID3D11Device* device) : device_(device) {
        device_->AddRef();
        device_->GetImmediateContext(&context_);
    }

    ~D3D11Queries() override {
        for (int slot = 0; slot < GpuTimer::kSlots; ++slot) {
            if (disjoint_[slot]) disjoint_[slot]->Release();
            for (ID3D11Query* stamp : stamps_[slot]) {
                if (stamp) stamp->Release();
            }
        }
        if (context_) context_->Release();
        device_->Release();
    }

    // All queries up front, so the render thread never creates anything.
    HRESULT Create() {
        D3D11_QUERY_DESC disjointDesc = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        D3D11_QUERY_DESC stampDesc = {D3D11_QUERY_TIMESTAMP, 0};
        for (int slot = 0; slot < GpuTimer::kSlots; ++slot) {
            HRESULT hr = device_->CreateQuery(&disjointDesc, &disjoint_[slot]);
            for (int point = 0; SUCCEEDED(hr) && point < kPointCount; ++point) {
                hr = device_->CreateQuery(&stampDesc, &stamps_[slot][point]);
            }
            if (FAILED(hr)) return hr;
        }
        return context_ ? S_OK : E_FAIL;
    }

    void BeginFrame(int slot) override { context_->Begin(disjoint_[slot]); }
    void Stamp(int slot, int point) override { context_->End(stamps_[slot][point]); }
    void EndFrame(int slot) override { context_->End(disjoint_[slot]); }

    // DONOTFLUSH: asking must not push the queued commands to the GPU early; Unity's present flushes them.
    GpuQueryResult TryRead(int slot, FrameMarks& marks, uint64_t* frequency) override {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint = {};
        if (context_->GetData(disjoint_[slot], &disjoint, sizeof(disjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
            return GpuQueryResult::NotReady;
        }
        if (disjoint.Disjoint) return GpuQueryResult::Disjoint;
        for (int point = 0; point < kPointCount; ++point) {
            if (!marks.Has(point)) continue;
            UINT64 ticks = 0;
            if (context_->GetData(stamps_[slot][point], &ticks, sizeof(ticks), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
                return GpuQueryResult::NotReady;
            }
            marks.stamps[point] = (int64_t)ticks;
        }
        *frequency = disjoint.Frequency;
        return GpuQueryResult::Ready;
    }

private:
    ID3D11Device* device_;
    ID3D11DeviceContext* context_ = nullptr;
    ID3D11Query* disjoint_[GpuTimer::kSlots] = {};
    ID3D11Query* stamps_[GpuTimer::kSlots][kPointCount] = {};
};

}  // namespace

std::unique_ptr<GpuQueries> CreateD3D11Queries(ID3D11Device* device, std::string* why) {
    auto queries = std::make_unique<D3D11Queries>(device);
    HRESULT hr = queries->Create();
    if (SUCCEEDED(hr)) return queries;
    char text[96];
    std::snprintf(text, sizeof(text), "creating Direct3D 11 timestamp queries failed (HRESULT 0x%08lX)", (unsigned long)hr);
    *why = text;
    return nullptr;
}

// ---- the game's session ----

namespace {

// g_lock guards the queries and the timer: the render thread uses them in its render events,
// and the game destroys its session on another thread. The render thread never waits while
// holding it.
std::mutex g_lock;
XrSession g_session = XR_NULL_HANDLE;
std::unique_ptr<GpuQueries> g_queries;
std::unique_ptr<GpuTimer> g_timer;
GpuTotals g_totals;  // kept across sessions: the plugin reads differences

std::atomic<int32_t> g_state{(int32_t)gpu_timing::State::NoSession};
std::mutex g_messageLock;
std::string g_message;  // why GPU timing is unavailable or failed

void SetState(gpu_timing::State state, const std::string& message) {
    g_state.store((int32_t)state);
    std::lock_guard<std::mutex> lock(g_messageLock);
    g_message = message;
}

void ReleaseSession() {
    g_timer.reset();
    g_queries.reset();
    g_session = XR_NULL_HANDLE;
    SetState(gpu_timing::State::NoSession, "");
}

}  // namespace

namespace gpu_timing {

void OnSessionCreated(XrSession session, const void* next) {
    std::lock_guard<std::mutex> lock(g_lock);
    ReleaseSession();  // a session the game never destroyed
    g_session = session;
    ID3D11Device* device = D3D11DeviceIn(next);
    if (!device) {
        SetState(State::NotD3D11, "the session isn't Direct3D 11");
        return;
    }
    std::string why;
    g_queries = CreateD3D11Queries(device, &why);
    if (!g_queries) {
        SetState(State::Failed, why);
        return;
    }
    g_timer = std::make_unique<GpuTimer>(*g_queries, g_totals);
    SetState(State::Running, "");
}

void OnSessionDestroying(XrSession session) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (session == g_session) ReleaseSession();
}

void FrameBoundary(int64_t slowNs) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_timer) g_timer->FrameBoundary(slowNs);
}

void Mark(int point) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_timer) g_timer->Mark(point);
}

State CurrentState() { return (State)g_state.load(); }

const GpuTotals& Totals() { return g_totals; }

std::string Status() {
    State state = CurrentState();
    if (state != State::NotD3D11 && state != State::Failed) return "";
    std::lock_guard<std::mutex> lock(g_messageLock);
    return (state == State::NotD3D11 ? "GPU timing unavailable: " : "GPU timing failed: ") + g_message;
}

}  // namespace gpu_timing
