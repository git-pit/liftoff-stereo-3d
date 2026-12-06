// Offline tests for LiftoffStereo3DLayer.dll: drive the layer through the OpenXR loader
// interface with a fake runtime underneath and check what reaches xrEndFrame.
// Usage: test_layer.exe <path to LiftoffStereo3DLayer.dll>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "layer_stats.h"
#include "openxr_min.h"

#pragma comment(lib, "d3d11.lib")

namespace {

int g_failures = 0;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

bool Near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

// ---- fake runtime ----
XrInstance const kInstance = reinterpret_cast<XrInstance>(0x1234);
XrSession const kSession = reinterpret_cast<XrSession>(0x5678);
XrSpace const kSpace = reinterpret_cast<XrSpace>(0x9abc);
XrSwapchain const kSwapchain = reinterpret_cast<XrSwapchain>(0xdef0);

std::vector<std::vector<unsigned char>> g_received;  // copies of each submitted layer
std::vector<XrStructureType> g_receivedTypes;
std::vector<XrCompositionLayerProjectionView> g_receivedViews;
bool g_viewsValid = true;
float g_eyeHalfIpd = 0.032f;
DWORD g_endFrameSleepMs = 0;
DWORD g_waitImageSleepMs = 0;
XrFrameState g_nextFrameState = {XR_TYPE_FRAME_STATE, nullptr, 0, 0, 1};  // what the fake xrWaitFrame returns
bool g_runtimeHasRefreshRate = true;      // the fake runtime offers XR_FB_display_refresh_rate
bool g_refreshRateEnabled = false;        // the instance was created with it
std::vector<std::string> g_instanceExtensions;  // what the last xrCreateInstance asked for
int g_instanceCreations = 0;

XrResult XRAPI_CALL Fake_xrEndFrame(XrSession session, const XrFrameEndInfo* info) {
    CHECK(session == kSession);
    if (g_endFrameSleepMs) Sleep(g_endFrameSleepMs);
    g_received.clear();
    g_receivedTypes.clear();
    g_receivedViews.clear();
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        const XrCompositionLayerBaseHeader* layer = info->layers[i];
        g_receivedTypes.push_back(layer->type);
        size_t size = layer->type == XR_TYPE_COMPOSITION_LAYER_QUAD ? sizeof(XrCompositionLayerQuad)
                                                                      : sizeof(XrCompositionLayerProjection);
        const unsigned char* bytes = reinterpret_cast<const unsigned char*>(layer);
        g_received.emplace_back(bytes, bytes + size);
        if (layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            auto* p = reinterpret_cast<const XrCompositionLayerProjection*>(layer);
            for (uint32_t v = 0; v < p->viewCount; ++v) g_receivedViews.push_back(p->views[v]);
        }
    }
    return XR_SUCCESS;
}

XrResult XRAPI_CALL Fake_xrLocateViews(XrSession, const XrViewLocateInfo* info, XrViewState* state, uint32_t capacity,
                                       uint32_t* count, XrView* views) {
    CHECK(info->type == XR_TYPE_VIEW_LOCATE_INFO);
    CHECK(info->space == kSpace);
    *count = 2;
    if (capacity < 2) return XR_SUCCESS;
    state->viewStateFlags =
        g_viewsValid ? (XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT) : 0;
    for (int eye = 0; eye < 2; ++eye) {
        views[eye].pose.orientation = {0, 0, 0, 1};
        views[eye].pose.position = {eye == 0 ? -g_eyeHalfIpd : g_eyeHalfIpd, 0, 0};
        views[eye].fov = {-0.8f, 0.8f, 0.8f, -0.8f};
    }
    return XR_SUCCESS;
}

XrResult XRAPI_CALL Fake_xrWaitFrame(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state) {
    CHECK(session == kSession && info && info->type == XR_TYPE_FRAME_WAIT_INFO);
    CHECK(state && state->type == XR_TYPE_FRAME_STATE);
    *state = g_nextFrameState;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL Fake_xrGetDisplayRefreshRateFB(XrSession session, float* rate) {
    CHECK(session == kSession && rate && g_refreshRateEnabled);
    *rate = 120.0f;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL Fake_xrWaitSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageWaitInfo* info) {
    CHECK(swapchain != XR_NULL_HANDLE && info && info->type == XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO);
    if (g_waitImageSleepMs) Sleep(g_waitImageSleepMs);
    return XR_SUCCESS;
}

// Swapchains of the fake runtime hold real Direct3D 11 textures on a WARP device, so the tests
// can read back what the layer copied into them.
ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;

struct FakeSwapchain {
    XrSwapchainCreateInfo info;
    std::vector<ID3D11Texture2D*> images;
    uint32_t acquired = 0;
    int lastReleased = -1;
    bool alive = true;
};
std::vector<FakeSwapchain> g_swapchains;  // handle = index + 1; never erased, so handles stay unique
int g_swapchainsDestroyed = 0;

FakeSwapchain* FindSwapchain(XrSwapchain handle) {
    size_t index = (size_t)reinterpret_cast<uintptr_t>(handle) - 1;
    return index < g_swapchains.size() && g_swapchains[index].alive ? &g_swapchains[index] : nullptr;
}

XrResult XRAPI_CALL Fake_xrCreateSession(XrInstance instance, const XrSessionCreateInfo* info, XrSession* session) {
    CHECK(instance == kInstance && info && info->type == XR_TYPE_SESSION_CREATE_INFO);
    *session = kSession;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL Fake_xrDestroySession(XrSession session) {
    CHECK(session == kSession);
    return XR_SUCCESS;
}

XrResult XRAPI_CALL Fake_xrCreateSwapchain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* swapchain) {
    CHECK(session == kSession && info && info->type == XR_TYPE_SWAPCHAIN_CREATE_INFO);
    FakeSwapchain created;
    created.info = *info;
    D3D11_TEXTURE2D_DESC desc = {info->width, info->height, 1, 1, (DXGI_FORMAT)info->format, {1, 0},
                                 D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    for (int i = 0; i < 3; ++i) {
        ID3D11Texture2D* texture = nullptr;
        CHECK(SUCCEEDED(g_device->CreateTexture2D(&desc, nullptr, &texture)));
        created.images.push_back(texture);
    }
    g_swapchains.push_back(created);
    *swapchain = reinterpret_cast<XrSwapchain>((uintptr_t)g_swapchains.size());
    return XR_SUCCESS;
}

XrResult XRAPI_CALL Fake_xrDestroySwapchain(XrSwapchain swapchain) {
    FakeSwapchain* s = FindSwapchain(swapchain);
    CHECK(s != nullptr);
    if (!s) return XR_ERROR_VALIDATION_FAILURE;
    for (ID3D11Texture2D* texture : s->images) {
        if (texture) texture->Release();
    }
    s->alive = false;
    ++g_swapchainsDestroyed;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL Fake_xrEnumerateSwapchainImages(XrSwapchain swapchain, uint32_t capacity, uint32_t* count,
                                                    XrSwapchainImageBaseHeader* images) {
    FakeSwapchain* s = FindSwapchain(swapchain);
    CHECK(s != nullptr);
    if (!s) return XR_ERROR_VALIDATION_FAILURE;
    *count = (uint32_t)s->images.size();
    if (capacity == 0) return XR_SUCCESS;
    auto* d3d = reinterpret_cast<XrSwapchainImageD3D11KHR*>(images);
    for (uint32_t i = 0; i < capacity && i < s->images.size(); ++i) {
        CHECK(d3d[i].type == XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR);
        d3d[i].texture = s->images[i];
    }
    return XR_SUCCESS;
}

XrResult XRAPI_CALL Fake_xrAcquireSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageAcquireInfo* info,
                                                 uint32_t* index) {
    FakeSwapchain* s = FindSwapchain(swapchain);
    CHECK(s != nullptr && info && info->type == XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO);
    if (!s) return XR_ERROR_VALIDATION_FAILURE;
    s->acquired = (uint32_t)((s->lastReleased + 1) % (int)s->images.size());
    *index = s->acquired;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL Fake_xrReleaseSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo* info) {
    FakeSwapchain* s = FindSwapchain(swapchain);
    CHECK(s != nullptr && info && info->type == XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO);
    if (!s) return XR_ERROR_VALIDATION_FAILURE;
    s->lastReleased = (int)s->acquired;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL Fake_xrGetInstanceProcAddr(XrInstance, const char* name, PFN_xrVoidFunction* fn) {
    struct Function {
        const char* name;
        PFN_xrVoidFunction fn;
    };
    const Function functions[] = {
        {"xrEndFrame", reinterpret_cast<PFN_xrVoidFunction>(&Fake_xrEndFrame)},
        {"xrLocateViews", reinterpret_cast<PFN_xrVoidFunction>(&Fake_xrLocateViews)},
        {"xrWaitFrame", reinterpret_cast<PFN_xrVoidFunction>(&Fake_xrWaitFrame)},
        {"xrWaitSwapchainImage", reinterpret_cast<PFN_xrVoidFunction>(&Fake_xrWaitSwapchainImage)},
        {"xrCreateSession", reinterpret_cast<PFN_xrVoidFunction>(&Fake_xrCreateSession)},
        {"xrDestroySession", reinterpret_cast<PFN_xrVoidFunction>(&Fake_xrDestroySession)},
        {"xrCreateSwapchain", reinterpret_cast<PFN_xrVoidFunction>(&Fake_xrCreateSwapchain)},
        {"xrDestroySwapchain", reinterpret_cast<PFN_xrVoidFunction>(&Fake_xrDestroySwapchain)},
        {"xrEnumerateSwapchainImages", reinterpret_cast<PFN_xrVoidFunction>(&Fake_xrEnumerateSwapchainImages)},
        {"xrAcquireSwapchainImage", reinterpret_cast<PFN_xrVoidFunction>(&Fake_xrAcquireSwapchainImage)},
        {"xrReleaseSwapchainImage", reinterpret_cast<PFN_xrVoidFunction>(&Fake_xrReleaseSwapchainImage)},
    };
    for (const Function& f : functions) {
        if (std::strcmp(name, f.name) == 0) {
            *fn = f.fn;
            return XR_SUCCESS;
        }
    }
    if (g_refreshRateEnabled && std::strcmp(name, "xrGetDisplayRefreshRateFB") == 0) {
        *fn = reinterpret_cast<PFN_xrVoidFunction>(&Fake_xrGetDisplayRefreshRateFB);
        return XR_SUCCESS;
    }
    *fn = nullptr;
    return XR_ERROR_FUNCTION_UNSUPPORTED;
}

// Like a runtime: refuses an instance asking for an extension it doesn't have.
XrResult XRAPI_CALL Fake_xrCreateApiLayerInstance(const XrInstanceCreateInfo* create, const XrApiLayerCreateInfo* info,
                                                  XrInstance* instance) {
    CHECK(info->nextInfo == nullptr);  // the layer must strip itself from the chain
    CHECK(create && create->type == XR_TYPE_INSTANCE_CREATE_INFO);
    ++g_instanceCreations;
    g_instanceExtensions.assign(create->enabledExtensionNames, create->enabledExtensionNames + create->enabledExtensionCount);
    bool refreshRate = false;
    for (const std::string& name : g_instanceExtensions) refreshRate = refreshRate || name == "XR_FB_display_refresh_rate";
    if (refreshRate && !g_runtimeHasRefreshRate) return XR_ERROR_EXTENSION_NOT_PRESENT;
    g_refreshRateEnabled = refreshRate;
    *instance = kInstance;
    return XR_SUCCESS;
}

XrCompositionLayerQuad MakeQuad(int width, int height) {
    XrCompositionLayerQuad q = {};
    q.type = XR_TYPE_COMPOSITION_LAYER_QUAD;
    q.layerFlags = 0;
    q.space = kSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = kSwapchain;
    q.subImage.imageRect = {{0, 0}, {width, height}};
    q.pose.orientation = {0, 0, 0, 1};
    q.pose.position = {0, 0, -2.0f};
    // Diagonal 1.6 m at the full image's aspect ratio.
    float aspect = (float)width / (float)height;
    float h = 1.6f / std::sqrt(1 + aspect * aspect);
    q.size = {aspect * h, h};
    return q;
}

XrResult Submit(PFN_xrEndFrame endFrame, const XrCompositionLayerQuad& quad) {
    const XrCompositionLayerBaseHeader* layers[1] = {reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad)};
    XrFrameEndInfo info = {XR_TYPE_FRAME_END_INFO, nullptr, 1000, XR_ENVIRONMENT_BLEND_MODE_OPAQUE, 1, layers};
    return endFrame(kSession, &info);
}

const XrCompositionLayerQuad& ReceivedQuad(size_t i) {
    return *reinterpret_cast<const XrCompositionLayerQuad*>(g_received[i].data());
}

// Creates the instance through the layer the way the game plugin does: asking for D3D11 only.
XrResult CreateInstanceThroughLayer(const XrNegotiateApiLayerRequest& request, XrInstance* instance) {
    XrApiLayerNextInfo next = {XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO, XR_API_LAYER_NEXT_INFO_STRUCT_VERSION,
                               sizeof(XrApiLayerNextInfo)};
    std::strcpy(next.layerName, "XR_APILAYER_LIFTOFF_stereo3d");
    next.nextGetInstanceProcAddr = &Fake_xrGetInstanceProcAddr;
    next.nextCreateApiLayerInstance = &Fake_xrCreateApiLayerInstance;
    next.next = nullptr;
    XrApiLayerCreateInfo layerInfo = {};
    layerInfo.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO;
    layerInfo.structVersion = XR_API_LAYER_CREATE_INFO_STRUCT_VERSION;
    layerInfo.structSize = sizeof(XrApiLayerCreateInfo);
    layerInfo.nextInfo = &next;
    const char* const extensions[] = {"XR_KHR_D3D11_enable"};
    XrInstanceCreateInfo create = {};
    create.type = XR_TYPE_INSTANCE_CREATE_INFO;
    create.enabledExtensionCount = 1;
    create.enabledExtensionNames = extensions;
    return request.createApiLayerInstance(&create, &layerInfo, instance);
}

typedef void (*PFN_GetStats)(LS3D_Stats*, int);
typedef void(__stdcall* PFN_RenderEvent)(int);
typedef void(__stdcall* PFN_RenderEventAndData)(int, void*);
typedef void (*PFN_SetOptions)(int, float, int);
typedef int (*PFN_GetStatus)(char*, int);

// Render events of the plugin: frame marks, and eye copies for the layer's eye swapchains.
const int kMono = 0x4C533300, kStereo = 0x4C533301, kWide = 0x4C533302, kEyeSwapchains = 0x4C533304;
const int kCopyLeftEye = 0x4C533320, kCopyRightEye = 0x4C533321;

// The layer's functions the tests drive (hooks as the game plugin gets them from the loader).
struct Layer {
    PFN_xrEndFrame endFrame;
    PFN_RenderEvent renderEvent;
    PFN_RenderEventAndData renderEventAndData;
    PFN_SetOptions setOptions;
    PFN_GetStats getStats;
    PFN_GetStatus getStatus;
    PFN_xrCreateSession createSession;
    PFN_xrDestroySession destroySession;
    PFN_xrCreateSwapchain createSwapchain;
};

LS3D_Stats ReadStats(PFN_GetStats getStats) {
    LS3D_Stats stats = {};
    getStats(&stats, (int)sizeof(stats));
    return stats;
}

int64_t QpcNow() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

int64_t QpcTicksPerMs() {
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    return frequency.QuadPart / 1000;
}

void* QpcData(int64_t ticks) { return reinterpret_cast<void*>((intptr_t)ticks); }

// Calls the hooked xrWaitFrame with the fake runtime predicting the given display time.
XrFrameState WaitFrame(PFN_xrWaitFrame waitFrame, XrTime displayTime, XrDuration period, XrBool32 shouldRender) {
    g_nextFrameState = {XR_TYPE_FRAME_STATE, nullptr, displayTime, period, shouldRender};
    XrFrameWaitInfo info = {XR_TYPE_FRAME_WAIT_INFO, nullptr};
    XrFrameState state = {XR_TYPE_FRAME_STATE, nullptr, 0, 0, 0};
    CHECK(waitFrame(kSession, &info, &state) == XR_SUCCESS);
    return state;
}

void TestWaitFrame(PFN_xrWaitFrame waitFrame, PFN_GetStats getStats) {
    std::printf("xrWaitFrame: frame state passes through; gaps in the display time count missed frames\n");
    const XrDuration P = 8333333;  // 120 Hz
    const XrTime t = 5000000000LL;
    LS3D_Stats before = ReadStats(getStats);
    XrFrameState state = WaitFrame(waitFrame, t, P, 1);
    CHECK(state.type == XR_TYPE_FRAME_STATE && state.predictedDisplayTime == t);
    CHECK(state.predictedDisplayPeriod == P && state.shouldRender == 1);
    WaitFrame(waitFrame, t + P, P, 1);
    WaitFrame(waitFrame, t + 2 * P, P, 1);
    WaitFrame(waitFrame, t + 4 * P, P, 1);  // one headset frame skipped
    LS3D_Stats after = ReadStats(getStats);
    CHECK(Near((float)after.displayPeriodMs, 8.333333f) && after.refreshSource == 1);  // the runtime's 120 Hz
    CHECK(after.waitFrames - before.waitFrames == 4);
    CHECK(after.missedFrames - before.missedFrames == 1);

    std::printf("xrWaitFrame: no missed frames while the runtime says not to render, or across a pause\n");
    WaitFrame(waitFrame, t + 7 * P, P, 0);
    WaitFrame(waitFrame, t + 8 * P, P, 1);
    WaitFrame(waitFrame, t + 8 * P + 2000000000LL, P, 1);  // goggles off for 2 s
    LS3D_Stats paused = ReadStats(getStats);
    CHECK(paused.missedFrames == after.missedFrames);
    CHECK(paused.waitFrames - after.waitFrames == 3);

    // SteamVR on the 120 Hz PSVR2 with the game at 60 fps reported a 16.7 ms period and display
    // times 16.7 ms apart: every other headset frame repeats the game's image, yet the counter read 0.
    std::printf("xrWaitFrame: a runtime pacing the game at half the headset's rate counts every other headset frame as missed\n");
    const XrTime t2 = t + 8 * P + 4000000000LL;
    WaitFrame(waitFrame, t2, 2 * P, 1);
    LS3D_Stats halfStart = ReadStats(getStats);
    for (int i = 1; i <= 4; ++i) WaitFrame(waitFrame, t2 + i * 2 * P, 2 * P, 1);
    LS3D_Stats half = ReadStats(getStats);
    CHECK(half.missedFrames - halfStart.missedFrames == 4);
    CHECK(Near((float)half.displayPeriodMs, 8.333333f) && Near((float)half.appPeriodMs, 16.666666f));
}

void TestRenderTiming(PFN_RenderEventAndData event, PFN_GetStats getStats, PFN_xrEndFrame endFrame,
                      const XrCompositionLayerQuad& screen) {
    const int kEyesBegin = 0x4C533310, kEyesEnd = 0x4C533311, kSubmit = 0x4C533312;
    std::printf("render events: eye pass and submit timing on the render thread\n");
    LS3D_Stats before = ReadStats(getStats);
    event(kEyesBegin, QpcData(QpcNow() - QpcTicksPerMs()));  // issued by the main thread 1 ms ago
    event(kEyesEnd, QpcData(QpcNow()));
    event(kSubmit, QpcData(QpcNow()));
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);  // the game plugin shows it
    LS3D_Stats after = ReadStats(getStats);
    CHECK(after.rtFrames - before.rtFrames == 1);
    CHECK(after.submits - before.submits == 1);
    CHECK(after.rtLagMs - before.rtLagMs >= 1.0);
    CHECK(after.rtEyesMs >= before.rtEyesMs && after.rtEyesToSubmitMs >= before.rtEyesToSubmitMs);
    CHECK(after.unsubmitted == before.unsubmitted);

    std::printf("render events: unknown ids change nothing\n");
    event(0x4C533313, QpcData(QpcNow()));
    event(0x4C533301, QpcData(QpcNow()));  // a frame mark belongs to the plain render event
    LS3D_Stats unchanged = ReadStats(getStats);
    CHECK(std::memcmp(&unchanged, &after, sizeof(after)) == 0);

    std::printf("render events: a submit the game plugin never ends counts as unsubmitted\n");
    event(kSubmit, QpcData(QpcNow()));
    event(kSubmit, QpcData(QpcNow()));
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    LS3D_Stats dropped = ReadStats(getStats);
    CHECK(dropped.unsubmitted - after.unsubmitted == 1);
    CHECK(dropped.submits - after.submits == 2);
    CHECK(dropped.rtFrameMs >= after.rtFrameMs);
}

void TestBlockedTime(PFN_GetStats getStats, PFN_xrEndFrame endFrame, PFN_xrWaitSwapchainImage waitImage,
                     const XrCompositionLayerQuad& screen) {
    std::printf("xrEndFrame: frames with layers are counted, time inside the runtime is added up\n");
    LS3D_Stats before = ReadStats(getStats);
    g_endFrameSleepMs = 2;
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    g_endFrameSleepMs = 0;
    XrFrameEndInfo empty = {XR_TYPE_FRAME_END_INFO, nullptr, 1000, XR_ENVIRONMENT_BLEND_MODE_OPAQUE, 0, nullptr};
    CHECK(endFrame(kSession, &empty) == XR_SUCCESS);
    LS3D_Stats after = ReadStats(getStats);
    CHECK(after.endFrames - before.endFrames == 1);
    CHECK(after.blockedEndFrameMs - before.blockedEndFrameMs >= 1.0);

    std::printf("xrWaitSwapchainImage: time inside the runtime is added up\n");
    g_waitImageSleepMs = 2;
    XrSwapchainImageWaitInfo waitInfo = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, 0x7FFFFFFFFFFFFFFFLL};
    CHECK(waitImage(kSwapchain, &waitInfo) == XR_SUCCESS);
    g_waitImageSleepMs = 0;
    LS3D_Stats waited = ReadStats(getStats);
    CHECK(waited.blockedWaitImageMs - after.blockedWaitImageMs >= 1.0);
}

void TestStatsSize(PFN_GetStats getStats) {
    std::printf("LS3D_GetStats writes no more than the size it is given\n");
    unsigned char buffer[sizeof(LS3D_Stats) + 16];
    std::memset(buffer, 0xCD, sizeof(buffer));
    getStats(reinterpret_cast<LS3D_Stats*>(buffer), 16);
    int32_t size = 0;
    std::memcpy(&size, buffer, sizeof(size));
    CHECK(size == (int32_t)sizeof(LS3D_Stats));
    bool guardIntact = true;
    for (size_t i = 16; i < sizeof(buffer); ++i) guardIntact = guardIntact && buffer[i] == 0xCD;
    CHECK(guardIntact);
}

float Diagonal(XrExtent2Df size) { return std::sqrt(size.width * size.width + size.height * size.height); }

void TestWideFrames(const Layer& layer) {
    std::printf("quad mode: a wide frame gives each eye a full image, at the game's diagonal and one eye's aspect\n");
    layer.setOptions(0, 0.063f, 0);
    layer.renderEvent(kWide);
    XrCompositionLayerQuad wide = MakeQuad(2560, 720);  // the game plugin sizes its quad for the whole image
    CHECK(Submit(layer.endFrame, wide) == XR_SUCCESS);
    CHECK(g_received.size() == 2);
    if (g_received.size() == 2) {
        const XrCompositionLayerQuad& left = ReceivedQuad(0);
        const XrCompositionLayerQuad& right = ReceivedQuad(1);
        CHECK(left.eyeVisibility == XR_EYE_VISIBILITY_LEFT && right.eyeVisibility == XR_EYE_VISIBILITY_RIGHT);
        CHECK(left.subImage.imageRect.offset.x == 0 && left.subImage.imageRect.extent.width == 1280);
        CHECK(right.subImage.imageRect.offset.x == 1280 && right.subImage.imageRect.extent.width == 1280);
        CHECK(left.subImage.imageRect.extent.height == 720 && right.subImage.imageRect.extent.height == 720);
        CHECK(Near(left.size.width / left.size.height, 16.0f / 9.0f));
        CHECK(Near(Diagonal(left.size), Diagonal(wide.size)));
        CHECK(Near(right.size.width, left.size.width) && Near(right.size.height, left.size.height));
        CHECK(Near(left.pose.position.x, -0.0315f) && Near(right.pose.position.x, 0.0315f));
    }

    std::printf("projection mode: a wide frame uses one eye's screen size for the field of view\n");
    layer.setOptions(1, 0.063f, 1);
    CHECK(Submit(layer.endFrame, wide) == XR_SUCCESS);
    CHECK(g_receivedViews.size() == 2);
    if (g_receivedViews.size() == 2) {
        const XrCompositionLayerProjectionView& l = g_receivedViews[0];
        const XrCompositionLayerProjectionView& r = g_receivedViews[1];
        float aspect = 16.0f / 9.0f;
        float h = Diagonal(wide.size) / std::sqrt(aspect * aspect + 1.0f), w = aspect * h;
        CHECK(Near(l.fov.angleRight, std::atan(w / 2 / 2.0f)) && Near(l.fov.angleLeft, -std::atan(w / 2 / 2.0f)));
        CHECK(Near(l.fov.angleUp, std::atan(h / 2 / 2.0f)) && Near(l.fov.angleDown, -std::atan(h / 2 / 2.0f)));
        CHECK(l.subImage.imageRect.extent.width == 1280 && r.subImage.imageRect.offset.x == 1280);
    }

    std::printf("a squeezed frame after a wide one keeps the game's quad size\n");
    layer.setOptions(0, 0.063f, 0);
    layer.renderEvent(kStereo);
    XrCompositionLayerQuad screen = MakeQuad(3440, 1440);
    CHECK(Submit(layer.endFrame, screen) == XR_SUCCESS);
    CHECK(g_received.size() == 2);
    if (g_received.size() == 2) {
        CHECK(Near(ReceivedQuad(0).size.width, screen.size.width) && Near(ReceivedQuad(0).size.height, screen.size.height));
    }
    layer.renderEvent(kMono);
}

ID3D11Device* CreateWarpDevice(ID3D11DeviceContext** context) {
    ID3D11Device* device = nullptr;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                   nullptr, context);
    return SUCCEEDED(hr) ? device : nullptr;
}

// Like Unity's sRGB render textures: typeless, so they can be viewed as sRGB or linear.
ID3D11Texture2D* MakeEyeTexture(ID3D11Device* device, UINT width, UINT height, uint32_t rgba) {
    std::vector<uint32_t> texels(width * height, rgba);
    D3D11_TEXTURE2D_DESC desc = {width, height, 1, 1, DXGI_FORMAT_R8G8B8A8_TYPELESS, {1, 0},
                                 D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    D3D11_SUBRESOURCE_DATA data = {texels.data(), width * 4, 0};
    ID3D11Texture2D* texture = nullptr;
    CHECK(SUCCEEDED(device->CreateTexture2D(&desc, &data, &texture)));
    return texture;
}

uint32_t ReadTexel(ID3D11Texture2D* texture) {
    D3D11_TEXTURE2D_DESC desc;
    texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(g_device->CreateTexture2D(&desc, nullptr, &staging))) return 0;
    g_context->CopyResource(staging, texture);
    uint32_t texel = 0;
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (SUCCEEDED(g_context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped))) {
        std::memcpy(&texel, mapped.pData, sizeof(texel));
        g_context->Unmap(staging, 0);
    }
    staging->Release();
    return texel;
}

// What the fake compositor shows for a subimage: its swapchain's image released last.
uint32_t ShownTexel(const XrSwapchainSubImage& image) {
    FakeSwapchain* s = FindSwapchain(image.swapchain);
    if (!s || s->lastReleased < 0) return 0;
    return ReadTexel(s->images[(size_t)s->lastReleased]);
}

void CreateD3D11Session(const Layer& layer, ID3D11Device* device) {
    XrGraphicsBindingD3D11KHR binding = {XR_TYPE_GRAPHICS_BINDING_D3D11_KHR, nullptr, device};
    XrSessionCreateInfo info = {XR_TYPE_SESSION_CREATE_INFO, &binding, 0, 1};
    XrSession session = nullptr;
    CHECK(layer.createSession(kInstance, &info, &session) == XR_SUCCESS && session == kSession);
}

// The game plugin's own swapchain; the eye swapchains take its format.
void CreateGameSwapchain(const Layer& layer, int64_t format) {
    XrSwapchainCreateInfo info = {XR_TYPE_SWAPCHAIN_CREATE_INFO, nullptr, 0,
                                  XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT,
                                  format, 1, 64, 32, 1, 1, 1};
    XrSwapchain swapchain = nullptr;
    CHECK(layer.createSwapchain(kSession, &info, &swapchain) == XR_SUCCESS);
}

void CopyEyes(const Layer& layer, ID3D11Texture2D* left, ID3D11Texture2D* right) {
    layer.renderEventAndData(kCopyLeftEye, left);
    layer.renderEventAndData(kCopyRightEye, right);
}

std::string StatusOf(const Layer& layer) {
    char status[512];
    layer.getStatus(status, sizeof(status));
    return status;
}

void TestEyeSwapchainCopies(const Layer& layer, const XrCompositionLayerQuad& eyeQuad) {
    std::printf("eye swapchains: each eye's texture is copied into its own swapchain and shown only to that eye\n");
    CreateD3D11Session(layer, g_device);
    CHECK(ReadStats(layer.getStats).eyeSwapchainState == 1);
    ID3D11Texture2D* left = MakeEyeTexture(g_device, 64, 32, 0x11223344);
    ID3D11Texture2D* right = MakeEyeTexture(g_device, 64, 32, 0x55667788);
    size_t swapchains = g_swapchains.size();
    CopyEyes(layer, left, right);  // before the game plugin's first frame: format unknown, nothing happens
    CHECK(g_swapchains.size() == swapchains);
    CreateGameSwapchain(layer, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    swapchains = g_swapchains.size();
    CopyEyes(layer, left, right);
    CHECK(g_swapchains.size() == swapchains + 2);
    if (g_swapchains.size() == swapchains + 2) {
        const XrSwapchainCreateInfo& info = g_swapchains.back().info;
        CHECK(info.width == 64 && info.height == 32 && info.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
        CHECK(info.usageFlags == 0x11 && info.sampleCount == 1 && info.arraySize == 1 && info.mipCount == 1);
    }
    LS3D_Stats before = ReadStats(layer.getStats);
    CHECK(Submit(layer.endFrame, eyeQuad) == XR_SUCCESS);
    CHECK(g_received.size() == 2);
    if (g_received.size() == 2) {
        const XrCompositionLayerQuad& l = ReceivedQuad(0);
        const XrCompositionLayerQuad& r = ReceivedQuad(1);
        CHECK(l.eyeVisibility == XR_EYE_VISIBILITY_LEFT && r.eyeVisibility == XR_EYE_VISIBILITY_RIGHT);
        CHECK(l.subImage.swapchain != kSwapchain && r.subImage.swapchain != kSwapchain);
        CHECK(l.subImage.swapchain != r.subImage.swapchain);
        CHECK(l.subImage.imageRect.offset.x == 0 && l.subImage.imageRect.extent.width == 64);
        CHECK(r.subImage.imageRect.offset.x == 0 && r.subImage.imageRect.extent.height == 32);
        CHECK(Near(l.size.width, eyeQuad.size.width) && Near(l.size.height, eyeQuad.size.height));
        CHECK(Near(l.pose.position.x, -0.0315f) && Near(r.pose.position.x, 0.0315f));
        CHECK(ShownTexel(l.subImage) == 0x11223344);
        CHECK(ShownTexel(r.subImage) == 0x55667788);
    }
    LS3D_Stats after = ReadStats(layer.getStats);
    CHECK(after.eyeSwapchainFrames - before.eyeSwapchainFrames == 1);
    CHECK(after.eyeSwapchainWidth == 64 && after.eyeSwapchainHeight == 32);
    CHECK(after.eyeSwapchainFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    CHECK(StatusOf(layer).find("eye swapchains 64x32") != std::string::npos);

    std::printf("eye swapchains: a new eye size recreates them; the screen keeps the game's diagonal at the new aspect\n");
    int destroyed = g_swapchainsDestroyed;
    ID3D11Texture2D* left2 = MakeEyeTexture(g_device, 96, 32, 0x99aabbcc);
    ID3D11Texture2D* right2 = MakeEyeTexture(g_device, 96, 32, 0xddeeff00);
    CopyEyes(layer, left2, right2);
    CHECK(g_swapchainsDestroyed - destroyed == 2);
    CHECK(Submit(layer.endFrame, eyeQuad) == XR_SUCCESS);
    CHECK(g_received.size() == 2);
    if (g_received.size() == 2) {
        const XrCompositionLayerQuad& l = ReceivedQuad(0);
        CHECK(l.subImage.imageRect.extent.width == 96);
        CHECK(Near(l.size.width / l.size.height, 3.0f));
        CHECK(Near(Diagonal(l.size), Diagonal(eyeQuad.size)));
        CHECK(ShownTexel(ReceivedQuad(1).subImage) == 0xddeeff00);
    }

    std::printf("eye swapchains: projection mode shows them too\n");
    layer.setOptions(1, 0.063f, 1);
    CHECK(Submit(layer.endFrame, eyeQuad) == XR_SUCCESS);
    CHECK(g_receivedViews.size() == 2);
    if (g_receivedViews.size() == 2) {
        CHECK(g_receivedViews[0].subImage.swapchain != kSwapchain && g_receivedViews[0].subImage.imageRect.extent.width == 96);
        CHECK(g_receivedViews[1].subImage.swapchain != g_receivedViews[0].subImage.swapchain);
    }
    layer.setOptions(0, 0.063f, 0);

    std::printf("eye swapchains: side-by-side frames free them, menus (mono frames) don't\n");
    destroyed = g_swapchainsDestroyed;
    layer.renderEvent(kMono);
    CHECK(g_swapchainsDestroyed == destroyed);
    layer.renderEvent(kWide);
    CHECK(g_swapchainsDestroyed - destroyed == 2);
    CHECK(ReadStats(layer.getStats).eyeSwapchainWidth == 0);
    layer.renderEvent(kEyeSwapchains);
    before = ReadStats(layer.getStats);
    CHECK(Submit(layer.endFrame, eyeQuad) == XR_SUCCESS);
    CHECK(g_received.size() == 1);
    CHECK(ReadStats(layer.getStats).eyeSwapchainFallbacks - before.eyeSwapchainFallbacks == 1);
    CopyEyes(layer, left2, right2);
    CHECK(Submit(layer.endFrame, eyeQuad) == XR_SUCCESS);
    CHECK(g_received.size() == 2);

    std::printf("eye swapchains: they are destroyed with the session\n");
    destroyed = g_swapchainsDestroyed;
    CHECK(layer.destroySession(kSession) == XR_SUCCESS);
    CHECK(g_swapchainsDestroyed - destroyed == 2);
    CHECK(ReadStats(layer.getStats).eyeSwapchainState == 0);
    CHECK(Submit(layer.endFrame, eyeQuad) == XR_SUCCESS);
    CHECK(g_received.size() == 1);

    for (ID3D11Texture2D* texture : {left, right, left2, right2}) texture->Release();
}

void TestEyeSwapchainFailures(const Layer& layer, const XrCompositionLayerQuad& eyeQuad) {
    ID3D11Texture2D* eye = MakeEyeTexture(g_device, 64, 32, 0x11223344);

    std::printf("eye swapchains: unavailable when the session isn't Direct3D 11\n");
    XrBaseInStructure vulkanBinding = {(XrStructureType)1000025000, nullptr};
    XrSessionCreateInfo vulkanSession = {XR_TYPE_SESSION_CREATE_INFO, &vulkanBinding, 0, 1};
    XrSession session = nullptr;
    CHECK(layer.createSession(kInstance, &vulkanSession, &session) == XR_SUCCESS);
    CreateGameSwapchain(layer, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    size_t swapchains = g_swapchains.size();
    CopyEyes(layer, eye, eye);
    CHECK(g_swapchains.size() == swapchains);
    CHECK(ReadStats(layer.getStats).eyeSwapchainState == 2);
    CHECK(StatusOf(layer).find("eye swapchains unavailable") != std::string::npos);
    CHECK(Submit(layer.endFrame, eyeQuad) == XR_SUCCESS);
    CHECK(g_received.size() == 1);
    CHECK(layer.destroySession(kSession) == XR_SUCCESS);

    std::printf("eye swapchains: textures they can't copy make them fail for the rest of the session\n");
    CreateD3D11Session(layer, g_device);
    CreateGameSwapchain(layer, DXGI_FORMAT_B8G8R8A8_UNORM);  // R8G8B8A8 textures can't be copied into it
    CopyEyes(layer, eye, eye);
    CHECK(ReadStats(layer.getStats).eyeSwapchainState == 3);
    CHECK(StatusOf(layer).find("eye swapchains failed") != std::string::npos);
    CreateGameSwapchain(layer, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    CopyEyes(layer, eye, eye);
    CHECK(ReadStats(layer.getStats).eyeSwapchainState == 3);
    CHECK(Submit(layer.endFrame, eyeQuad) == XR_SUCCESS);
    CHECK(g_received.size() == 1);
    CHECK(layer.destroySession(kSession) == XR_SUCCESS);

    ID3D11DeviceContext* otherContext = nullptr;
    ID3D11Device* otherDevice = CreateWarpDevice(&otherContext);
    CHECK(otherDevice != nullptr);
    if (otherDevice) {
        CreateD3D11Session(layer, g_device);
        CreateGameSwapchain(layer, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
        ID3D11Texture2D* foreign = MakeEyeTexture(otherDevice, 64, 32, 0);
        CopyEyes(layer, foreign, foreign);
        CHECK(ReadStats(layer.getStats).eyeSwapchainState == 3);
        CHECK(layer.destroySession(kSession) == XR_SUCCESS);
        foreign->Release();
        otherContext->Release();
        otherDevice->Release();
    }
    eye->Release();
}

void TestEyeSwapchains(const Layer& layer) {
    const XrCompositionLayerQuad eyeQuad = MakeQuad(64, 32);  // the game plugin got the left eye's 64x32 image
    std::printf("eye swapchains: without a session, frames marked for them show the game plugin's image\n");
    LS3D_Stats before = ReadStats(layer.getStats);
    CHECK(before.eyeSwapchainState == 0);
    layer.setOptions(0, 0.063f, 0);
    layer.renderEvent(kEyeSwapchains);
    CHECK(Submit(layer.endFrame, eyeQuad) == XR_SUCCESS);
    CHECK(g_received.size() == 1 && std::memcmp(g_received[0].data(), &eyeQuad, sizeof(eyeQuad)) == 0);
    CHECK(ReadStats(layer.getStats).eyeSwapchainFallbacks - before.eyeSwapchainFallbacks == 1);

    TestEyeSwapchainCopies(layer, eyeQuad);
    TestEyeSwapchainFailures(layer, eyeQuad);
    layer.renderEvent(kMono);
}

void TestRefreshRateFallback(const XrNegotiateApiLayerRequest& request, const Layer& layer, PFN_xrWaitFrame waitFrame) {
    std::printf("instance creation: a runtime without XR_FB_display_refresh_rate gets the game's request unchanged\n");
    g_runtimeHasRefreshRate = false;
    int creations = g_instanceCreations;
    XrInstance instance = nullptr;
    CHECK(CreateInstanceThroughLayer(request, &instance) == XR_SUCCESS && instance == kInstance);
    CHECK(g_instanceCreations - creations == 2);
    CHECK(g_instanceExtensions.size() == 1 && g_instanceExtensions[0] == "XR_KHR_D3D11_enable");

    std::printf("xrWaitFrame: without the runtime's refresh rate, the shortest period reported this session counts\n");
    CreateD3D11Session(layer, g_device);
    const XrDuration P = 8333333;
    const XrTime t = 20000000000LL;
    LS3D_Stats before = ReadStats(layer.getStats);
    WaitFrame(waitFrame, t, 2 * P, 1);
    WaitFrame(waitFrame, t + 2 * P, 2 * P, 1);  // nothing shorter seen yet: no way to tell a miss
    LS3D_Stats slow = ReadStats(layer.getStats);
    CHECK(slow.refreshSource == 2 && Near((float)slow.displayPeriodMs, 16.666666f));
    CHECK(slow.missedFrames == before.missedFrames);
    WaitFrame(waitFrame, t + 3 * P, P, 1);  // the game kept up for one frame
    WaitFrame(waitFrame, t + 5 * P, 2 * P, 1);
    LS3D_Stats after = ReadStats(layer.getStats);
    CHECK(Near((float)after.displayPeriodMs, 8.333333f));
    CHECK(after.missedFrames - before.missedFrames == 1);
    CHECK(layer.destroySession(kSession) == XR_SUCCESS);
    g_runtimeHasRefreshRate = true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: test_layer <LiftoffStereo3DLayer.dll>\n");
        return 2;
    }
    HMODULE dll = LoadLibraryA(argv[1]);
    if (!dll) {
        std::printf("Could not load %s (error %lu)\n", argv[1], GetLastError());
        return 2;
    }
    typedef XrResult(XRAPI_PTR * PFN_Negotiate)(const XrNegotiateLoaderInfo*, const char*, XrNegotiateApiLayerRequest*);
    typedef int (*PFN_IsActive)();
    typedef float (*PFN_GetMeasuredIpd)();
    typedef void* (*PFN_GetRenderEventFunc)();
    auto negotiate = reinterpret_cast<PFN_Negotiate>(GetProcAddress(dll, "xrNegotiateLoaderApiLayerInterface"));
    auto isActive = reinterpret_cast<PFN_IsActive>(GetProcAddress(dll, "LS3D_IsActive"));
    auto setOptions = reinterpret_cast<PFN_SetOptions>(GetProcAddress(dll, "LS3D_SetOptions"));
    auto getMeasuredIpd = reinterpret_cast<PFN_GetMeasuredIpd>(GetProcAddress(dll, "LS3D_GetMeasuredIpd"));
    CHECK(getMeasuredIpd != nullptr);
    auto getRenderEventFunc = reinterpret_cast<PFN_GetRenderEventFunc>(GetProcAddress(dll, "LS3D_GetRenderEventFunc"));
    auto getStatus = reinterpret_cast<PFN_GetStatus>(GetProcAddress(dll, "LS3D_GetStatus"));
    auto getStats = reinterpret_cast<PFN_GetStats>(GetProcAddress(dll, "LS3D_GetStats"));
    auto getRenderEventAndDataFunc =
        reinterpret_cast<PFN_GetRenderEventFunc>(GetProcAddress(dll, "LS3D_GetRenderEventAndDataFunc"));
    CHECK(negotiate && isActive && setOptions && getRenderEventFunc && getStatus && getStats && getRenderEventAndDataFunc);
    if (!negotiate || !isActive || !setOptions || !getRenderEventFunc || !getStatus || !getStats ||
        !getRenderEventAndDataFunc) {
        return 1;
    }
    auto renderEvent = reinterpret_cast<PFN_RenderEvent>(getRenderEventFunc());
    auto renderEventAndData = reinterpret_cast<PFN_RenderEventAndData>(getRenderEventAndDataFunc());
    g_device = CreateWarpDevice(&g_context);
    CHECK(g_device != nullptr);
    if (!g_device) return 1;

    std::printf("negotiation\n");
    XrNegotiateLoaderInfo loaderInfo = {XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, XR_LOADER_INFO_STRUCT_VERSION,
                                        sizeof(XrNegotiateLoaderInfo), 1, 1, XR_MAKE_VERSION(1, 0, 0),
                                        XR_MAKE_VERSION(1, 0x3ff, 0xfff)};
    XrNegotiateApiLayerRequest request = {XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST,
                                          XR_API_LAYER_INFO_STRUCT_VERSION, sizeof(XrNegotiateApiLayerRequest)};
    CHECK(negotiate(&loaderInfo, "XR_APILAYER_LIFTOFF_stereo3d", &request) == XR_SUCCESS);
    CHECK(request.layerInterfaceVersion == 1);
    CHECK(request.getInstanceProcAddr && request.createApiLayerInstance);
    XrNegotiateApiLayerRequest wrongName = {XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST,
                                            XR_API_LAYER_INFO_STRUCT_VERSION, sizeof(XrNegotiateApiLayerRequest)};
    CHECK(negotiate(&loaderInfo, "XR_APILAYER_other", &wrongName) != XR_SUCCESS);
    CHECK(isActive() == 0);

    std::printf("instance creation: the layer adds XR_FB_display_refresh_rate to the game's extensions\n");
    XrInstance instance = nullptr;
    CHECK(CreateInstanceThroughLayer(request, &instance) == XR_SUCCESS);
    CHECK(instance == kInstance);
    CHECK(isActive() == 1);
    CHECK(g_instanceCreations == 1 && g_instanceExtensions.size() == 2);
    if (g_instanceExtensions.size() == 2)
        CHECK(g_instanceExtensions[0] == "XR_KHR_D3D11_enable" &&
              g_instanceExtensions[1] == "XR_FB_display_refresh_rate");

    PFN_xrVoidFunction fn = nullptr;
    CHECK(request.getInstanceProcAddr(instance, "xrEndFrame", &fn) == XR_SUCCESS);
    auto endFrame = reinterpret_cast<PFN_xrEndFrame>(fn);
    CHECK(endFrame && endFrame != &Fake_xrEndFrame);
    CHECK(request.getInstanceProcAddr(instance, "xrLocateViews", &fn) == XR_SUCCESS);
    CHECK(fn == reinterpret_cast<PFN_xrVoidFunction>(&Fake_xrLocateViews));
    CHECK(request.getInstanceProcAddr(instance, "xrGetInstanceProcAddr", &fn) == XR_SUCCESS);
    CHECK(fn == reinterpret_cast<PFN_xrVoidFunction>(request.getInstanceProcAddr));
    CHECK(request.getInstanceProcAddr(instance, "xrWaitFrame", &fn) == XR_SUCCESS);
    auto waitFrame = reinterpret_cast<PFN_xrWaitFrame>(fn);
    CHECK(waitFrame && waitFrame != &Fake_xrWaitFrame);
    CHECK(request.getInstanceProcAddr(instance, "xrWaitSwapchainImage", &fn) == XR_SUCCESS);
    auto waitImage = reinterpret_cast<PFN_xrWaitSwapchainImage>(fn);
    CHECK(waitImage && waitImage != &Fake_xrWaitSwapchainImage);
    CHECK(request.getInstanceProcAddr(instance, "xrCreateSession", &fn) == XR_SUCCESS);
    auto createSession = reinterpret_cast<PFN_xrCreateSession>(fn);
    CHECK(createSession && createSession != &Fake_xrCreateSession);
    CHECK(request.getInstanceProcAddr(instance, "xrDestroySession", &fn) == XR_SUCCESS);
    auto destroySession = reinterpret_cast<PFN_xrDestroySession>(fn);
    CHECK(destroySession && destroySession != &Fake_xrDestroySession);
    CHECK(request.getInstanceProcAddr(instance, "xrCreateSwapchain", &fn) == XR_SUCCESS);
    auto createSwapchain = reinterpret_cast<PFN_xrCreateSwapchain>(fn);
    CHECK(createSwapchain && createSwapchain != &Fake_xrCreateSwapchain);
    CHECK(request.getInstanceProcAddr(instance, "xrAcquireSwapchainImage", &fn) == XR_SUCCESS);
    CHECK(fn == reinterpret_cast<PFN_xrVoidFunction>(&Fake_xrAcquireSwapchainImage));  // not hooked
    if (!endFrame || !waitFrame || !waitImage || !createSession || !destroySession || !createSwapchain) return 1;
    const Layer layer = {endFrame, renderEvent, renderEventAndData, setOptions, getStats,
                         getStatus, createSession, destroySession, createSwapchain};

    std::printf("mono frames pass through\n");
    XrCompositionLayerQuad screen = MakeQuad(3440, 1440);
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    CHECK(g_received.size() == 1);
    CHECK(std::memcmp(g_received[0].data(), &screen, sizeof(screen)) == 0);

    std::printf("unknown render events change nothing\n");
    renderEvent(1);
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    CHECK(g_received.size() == 1);

    std::printf("quad mode: a frame marked stereo becomes one quad per eye\n");
    setOptions(0, 0.063f, 0);  // fixed screen separation
    renderEvent(kStereo);
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    CHECK(g_received.size() == 2);
    if (g_received.size() == 2) {
        const XrCompositionLayerQuad& left = ReceivedQuad(0);
        const XrCompositionLayerQuad& right = ReceivedQuad(1);
        CHECK(left.type == XR_TYPE_COMPOSITION_LAYER_QUAD && right.type == XR_TYPE_COMPOSITION_LAYER_QUAD);
        CHECK(left.eyeVisibility == XR_EYE_VISIBILITY_LEFT);
        CHECK(right.eyeVisibility == XR_EYE_VISIBILITY_RIGHT);
        CHECK(left.subImage.swapchain == kSwapchain && right.subImage.swapchain == kSwapchain);
        CHECK(left.subImage.imageRect.offset.x == 0 && left.subImage.imageRect.extent.width == 1720);
        CHECK(right.subImage.imageRect.offset.x == 1720 && right.subImage.imageRect.extent.width == 1720);
        CHECK(left.subImage.imageRect.extent.height == 1440 && right.subImage.imageRect.extent.height == 1440);
        // Each half is stretched over the full screen: the quad keeps the game's size.
        CHECK(Near(left.size.width, screen.size.width) && Near(left.size.height, screen.size.height));
        CHECK(Near(right.size.width, screen.size.width) && Near(right.size.height, screen.size.height));
        CHECK(Near(left.pose.position.x, -0.0315f) && Near(right.pose.position.x, 0.0315f));
        CHECK(Near(left.pose.position.z, -2.0f) && Near(right.pose.position.z, -2.0f));
    }

    std::printf("the stereo mark lasts until the plugin marks a mono frame\n");
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    CHECK(g_received.size() == 2);
    renderEvent(kMono);
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    CHECK(g_received.size() == 1 && std::memcmp(g_received[0].data(), &screen, sizeof(screen)) == 0);

    std::printf("quad mode: automatic IPD uses the headset's eye distance\n");
    setOptions(0, 0.063f, 1);
    renderEvent(kStereo);
    g_eyeHalfIpd = 0.034f;
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    if (g_received.size() == 2) {
        CHECK(Near(ReceivedQuad(0).pose.position.x, -0.034f) && Near(ReceivedQuad(1).pose.position.x, 0.034f));
    }
    if (getMeasuredIpd) CHECK(Near(getMeasuredIpd(), 0.068f));
    std::printf("quad mode: automatic IPD falls back to the configured value without tracking\n");
    g_viewsValid = false;
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    if (g_received.size() == 2) CHECK(Near(ReceivedQuad(1).pose.position.x, 0.0315f));
    g_viewsValid = true;
    g_eyeHalfIpd = 0.0f;  // implausible IPD (0 mm) is ignored too
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    if (g_received.size() == 2) CHECK(Near(ReceivedQuad(1).pose.position.x, 0.0315f));
    g_eyeHalfIpd = 0.032f;
    setOptions(0, 0.063f, 0);

    std::printf("quad mode: rotated quad moves the eyes apart along its own x axis\n");
    renderEvent(kStereo);
    XrCompositionLayerQuad turned = screen;
    turned.pose.orientation = {0, 0.70710678f, 0, 0.70710678f};  // 90 degrees about +y
    CHECK(Submit(endFrame, turned) == XR_SUCCESS);
    if (g_received.size() == 2) {
        // Local +x maps to world -z for this rotation.
        CHECK(Near(ReceivedQuad(0).pose.position.z, -2.0f + 0.0315f));
        CHECK(Near(ReceivedQuad(1).pose.position.z, -2.0f - 0.0315f));
        CHECK(Near(ReceivedQuad(0).pose.position.x, 0.0f));
    }

    std::printf("quads already limited to one eye are left alone\n");
    XrCompositionLayerQuad leftOnly = screen;
    leftOnly.eyeVisibility = XR_EYE_VISIBILITY_LEFT;
    CHECK(Submit(endFrame, leftOnly) == XR_SUCCESS);
    CHECK(g_received.size() == 1);

    std::printf("projection mode: one projection layer with a view per eye\n");
    setOptions(1, 0.063f, 1);
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    CHECK(g_receivedTypes.size() == 1 && g_receivedTypes[0] == XR_TYPE_COMPOSITION_LAYER_PROJECTION);
    CHECK(g_receivedViews.size() == 2);
    if (g_receivedViews.size() == 2) {
        const XrCompositionLayerProjectionView& l = g_receivedViews[0];
        const XrCompositionLayerProjectionView& r = g_receivedViews[1];
        CHECK(l.type == XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW);
        CHECK(l.subImage.imageRect.offset.x == 0 && l.subImage.imageRect.extent.width == 1720);
        CHECK(r.subImage.imageRect.offset.x == 1720 && r.subImage.imageRect.extent.width == 1720);
        CHECK(Near(l.pose.position.x, -0.032f) && Near(r.pose.position.x, 0.032f));
        // Screen 2 m straight ahead: symmetric field of view covering the game's quad, identical per eye.
        float halfW = screen.size.width / 2, halfH = screen.size.height / 2;
        CHECK(Near(l.fov.angleRight, std::atan(halfW / 2.0f)) && Near(l.fov.angleLeft, -std::atan(halfW / 2.0f)));
        CHECK(Near(l.fov.angleUp, std::atan(halfH / 2.0f)) && Near(l.fov.angleDown, -std::atan(halfH / 2.0f)));
        CHECK(Near(l.fov.angleLeft, r.fov.angleLeft) && Near(l.fov.angleUp, r.fov.angleUp));
    }

    std::printf("projection mode: untracked views fall back to quads\n");
    g_viewsValid = false;
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    CHECK(g_receivedTypes.size() == 2 && g_receivedTypes[0] == XR_TYPE_COMPOSITION_LAYER_QUAD);
    g_viewsValid = true;
    renderEvent(kMono);

    TestWideFrames(layer);
    TestEyeSwapchains(layer);
    TestWaitFrame(waitFrame, getStats);
    TestRenderTiming(renderEventAndData, getStats, endFrame, screen);
    TestBlockedTime(getStats, endFrame, waitImage, screen);
    TestStatsSize(getStats);
    TestRefreshRateFallback(request, layer, waitFrame);  // last: it re-creates the instance without the extension

    char status[256];
    getStatus(status, sizeof(status));
    std::printf("status: %s\n", status);
    g_context->Release();
    g_device->Release();

    std::printf(g_failures == 0 ? "ALL TESTS PASSED\n" : "%d CHECK(S) FAILED\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
