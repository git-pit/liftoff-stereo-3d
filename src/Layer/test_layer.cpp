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

#include "gpu_timing.h"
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
// Each eye sees further outwards than towards the nose, like a real headset (radians: left, right, up, down).
const XrFovf kEyeFov[2] = {{-0.9f, 0.7f, 0.8f, -0.85f}, {-0.7f, 0.9f, 0.8f, -0.85f}};
DWORD g_endFrameSleepMs = 0;
DWORD g_waitImageSleepMs = 0;
DWORD g_waitFrameSleepMs = 0;
XrFrameState g_nextFrameState = {XR_TYPE_FRAME_STATE, nullptr, 0, 0, 1};  // what the fake xrWaitFrame returns
bool g_runtimeHasRefreshRate = true;      // the fake runtime offers XR_FB_display_refresh_rate
bool g_refreshRateEnabled = false;        // the instance was created with it
bool g_runtimeHasCylinder = true;         // the fake runtime offers XR_KHR_composition_layer_cylinder
bool g_cylinderEnabled = false;           // the instance was created with it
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
                      : layer->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR ? sizeof(XrCompositionLayerCylinderKHR)
                                                                              : sizeof(XrCompositionLayerProjection);
        // A cylinder layer is only valid on an instance with the extension enabled.
        if (layer->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) CHECK(g_cylinderEnabled);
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
        views[eye].fov = kEyeFov[eye];
    }
    return XR_SUCCESS;
}

// The runtime's recommended eye image size; the right eye's is a little narrower, so the layer
// must take the larger of the two.
const uint32_t kRecommendedWidth = 1800, kRecommendedHeight = 1900;
XrSystemId g_viewConfigurationSystem = 0;  // the system the layer last asked about

XrResult XRAPI_CALL Fake_xrEnumerateViewConfigurationViews(XrInstance instance, XrSystemId system, XrViewConfigurationType type,
                                                           uint32_t capacity, uint32_t* count, XrViewConfigurationView* views) {
    CHECK(instance == kInstance && type == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO && count);
    g_viewConfigurationSystem = system;
    *count = 2;
    if (capacity == 0) return XR_SUCCESS;
    if (capacity < 2) return -11;  // XR_ERROR_SIZE_INSUFFICIENT
    for (uint32_t i = 0; i < 2; ++i) {
        CHECK(views[i].type == XR_TYPE_VIEW_CONFIGURATION_VIEW);
        views[i].recommendedImageRectWidth = i == 0 ? kRecommendedWidth : kRecommendedWidth - 20;
        views[i].recommendedImageRectHeight = kRecommendedHeight;
        views[i].maxImageRectWidth = views[i].maxImageRectHeight = 8192;
        views[i].recommendedSwapchainSampleCount = views[i].maxSwapchainSampleCount = 1;
    }
    return XR_SUCCESS;
}

XrResult XRAPI_CALL Fake_xrWaitFrame(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state) {
    CHECK(session == kSession && info && info->type == XR_TYPE_FRAME_WAIT_INFO);
    CHECK(state && state->type == XR_TYPE_FRAME_STATE);
    if (g_waitFrameSleepMs) Sleep(g_waitFrameSleepMs);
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
        {"xrEnumerateViewConfigurationViews", reinterpret_cast<PFN_xrVoidFunction>(&Fake_xrEnumerateViewConfigurationViews)},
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
    bool refreshRate = false, cylinder = false;
    for (const std::string& name : g_instanceExtensions) {
        refreshRate = refreshRate || name == "XR_FB_display_refresh_rate";
        cylinder = cylinder || name == "XR_KHR_composition_layer_cylinder";
    }
    if ((refreshRate && !g_runtimeHasRefreshRate) || (cylinder && !g_runtimeHasCylinder)) return XR_ERROR_EXTENSION_NOT_PRESENT;
    g_refreshRateEnabled = refreshRate;
    g_cylinderEnabled = cylinder;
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
typedef int (*PFN_GetEyeViews)(XrFovf*, XrPosef*);
typedef int (*PFN_GetRecommendedEyeSize)(int*, int*);
typedef void (*PFN_GetCounters)(uint64_t*, uint64_t*, uint64_t*, uint64_t*);
typedef void (*PFN_SetScreenCurve)(float);
typedef int (*PFN_HasCylinderLayers)();

// Render events of the plugin: frame marks, and eye copies for the layer's eye swapchains.
const int kMono = 0x4C533300, kStereo = 0x4C533301, kWide = 0x4C533302, kEyeSwapchains = 0x4C533304;
const int kImmersive = 0x4C533303, kImmersiveEyeSwapchains = 0x4C533305;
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

    std::printf("xrWaitFrame: time inside the runtime is added up\n");
    g_waitFrameSleepMs = 2;
    WaitFrame(waitFrame, t2 + 10 * P, 2 * P, 1);
    g_waitFrameSleepMs = 0;
    CHECK(ReadStats(getStats).blockedWaitFrameMs - half.blockedWaitFrameMs >= 1.0);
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
    event(0x4C53331F, QpcData(QpcNow()));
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

bool SameFov(const XrFovf& a, const XrFovf& b) {
    return Near(a.angleLeft, b.angleLeft) && Near(a.angleRight, b.angleRight) && Near(a.angleUp, b.angleUp) &&
           Near(a.angleDown, b.angleDown);
}

const float kPi = 3.14159265f;

// A screen as the game plugin places it: diagonalDegrees of diagonal field of view at the given
// aspect, 2 m from the head, tilted up by pitch (radians) about the head's x axis.
XrCompositionLayerQuad MakeScreen(int width, int height, float diagonalDegrees, float pitch = 0.0f) {
    XrCompositionLayerQuad q = MakeQuad(width, height);
    float aspect = (float)width / (float)height;
    float diagonal = 2.0f * 2.0f * std::tan(diagonalDegrees * kPi / 360.0f);
    float h = diagonal / std::sqrt(aspect * aspect + 1.0f);
    q.size = {aspect * h, h};
    q.pose.position = {0.0f, 2.0f * std::sin(pitch), -2.0f * std::cos(pitch)};
    q.pose.orientation = {std::sin(pitch / 2), 0.0f, 0.0f, std::cos(pitch / 2)};
    return q;
}

// How far inside both eyes' views every corner of a screen tilted by pitch is, in tangent units
// (negative: a corner is outside), with both eyes seeing it where it is (as in a mono frame).
// Worked out directly from the corners' directions, independently of the layer's plane test.
float ViewMargin(const XrCompositionLayerQuad& q, float pitch) {
    float margin = 1e9f;
    for (int eye = 0; eye < 2; ++eye) {
        XrVector3f eyePos = {eye == 0 ? -g_eyeHalfIpd : g_eyeHalfIpd, 0.0f, 0.0f};
        for (int corner = 0; corner < 4; ++corner) {
            float a = (corner & 1 ? 0.5f : -0.5f) * q.size.width;
            float b = (corner & 2 ? 0.5f : -0.5f) * q.size.height;
            float x = q.pose.position.x + a - eyePos.x;
            float y = q.pose.position.y + b * std::cos(pitch);
            float depth = -(q.pose.position.z + b * std::sin(pitch));
            if (depth <= 0.0f) return -1.0f;
            float tx = x / depth, ty = y / depth;
            const XrFovf& fov = kEyeFov[eye];
            margin = std::fmin(margin, std::fmin(std::tan(fov.angleRight) - tx, tx - std::tan(fov.angleLeft)));
            margin = std::fmin(margin, std::fmin(std::tan(fov.angleUp) - ty, ty - std::tan(fov.angleDown)));
        }
    }
    return margin;
}

void TestScreenClamp(const Layer& layer) {
    // Validation 3.2's conservative bounds at 2 m: half width d * min over eyes and sides of
    // tan(angle) - ipd/2 (the nose side, 0.7 rad, binds), half height d * tan(min(up, -down)).
    const float halfWidthBound = 2.0f * std::tan(0.7f) - g_eyeHalfIpd;
    const float halfHeightBound = 2.0f * std::tan(0.8f);

    std::printf("screen size limit: a 150 degree screen is shrunk to fit both eyes' views, aspect kept\n");
    layer.setOptions(0, 0.063f, 1);
    layer.renderEvent(kMono);
    LS3D_Stats before = ReadStats(layer.getStats);
    XrCompositionLayerQuad huge = MakeScreen(1600, 900, 150.0f);
    CHECK(Submit(layer.endFrame, huge) == XR_SUCCESS);
    CHECK(g_received.size() == 1);
    if (g_received.size() == 1) {
        const XrCompositionLayerQuad& shown = ReceivedQuad(0);
        CHECK(Near(shown.size.width / shown.size.height, 16.0f / 9.0f));
        CHECK(shown.size.width / 2 <= halfWidthBound + 1e-4f && shown.size.height / 2 <= halfHeightBound + 1e-4f);
        CHECK(shown.size.width / 2 >= halfWidthBound - 1e-3f);  // no smaller than it has to be
        CHECK(ViewMargin(shown, 0.0f) >= -1e-4f);
        CHECK(shown.subImage.imageRect.extent.width == 1600 && Near(shown.pose.position.z, -2.0f));
    }
    LS3D_Stats after = ReadStats(layer.getStats);
    CHECK(after.screenClamps - before.screenClamps == 1);

    std::printf("screen size limit: a 40 degree screen is left alone\n");
    XrCompositionLayerQuad modest = MakeScreen(1600, 900, 40.0f);
    CHECK(Submit(layer.endFrame, modest) == XR_SUCCESS);
    CHECK(g_received.size() == 1 && std::memcmp(g_received[0].data(), &modest, sizeof(modest)) == 0);
    CHECK(ReadStats(layer.getStats).screenClamps == after.screenClamps);

    std::printf("screen size limit: a screen tilted 20 degrees up keeps every corner in view, the outermost on its edge\n");
    const float pitch = 20.0f * kPi / 180.0f;
    XrCompositionLayerQuad tilted = MakeScreen(1600, 900, 120.0f, pitch);
    CHECK(ViewMargin(tilted, pitch) < 0.0f);
    CHECK(Submit(layer.endFrame, tilted) == XR_SUCCESS);
    if (g_received.size() == 1) {
        float margin = ViewMargin(ReceivedQuad(0), pitch);
        CHECK(margin >= -1e-4f && margin < 1e-3f);
    }
    CHECK(ReadStats(layer.getStats).screenClamps - after.screenClamps == 1);

    std::printf("screen size limit: each eye's screen of a split frame is shrunk the same way\n");
    layer.renderEvent(kWide);
    XrCompositionLayerQuad wide = MakeScreen(2560, 720, 150.0f);
    LS3D_Stats beforeWide = ReadStats(layer.getStats);
    CHECK(Submit(layer.endFrame, wide) == XR_SUCCESS);
    CHECK(g_received.size() == 2);
    if (g_received.size() == 2) {
        const XrCompositionLayerQuad& left = ReceivedQuad(0);
        CHECK(Near(left.size.width / left.size.height, 16.0f / 9.0f));
        CHECK(left.size.width / 2 <= halfWidthBound + 1e-4f && left.size.width / 2 >= halfWidthBound - 1e-3f);
        CHECK(Near(ReceivedQuad(1).size.width, left.size.width));
    }
    CHECK(ReadStats(layer.getStats).screenClamps - beforeWide.screenClamps == 1);
    layer.renderEvent(kMono);
    layer.setOptions(0, 0.063f, 0);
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

// ---- curved screen ----

const XrCompositionLayerCylinderKHR& ReceivedCylinder(size_t i) {
    return *reinterpret_cast<const XrCompositionLayerCylinderKHR*>(g_received[i].data());
}

// A point on a cylinder layer whose orientation is pitch (radians) about x: b radians around the
// axis from the middle of the section, t metres up the axis.
XrVector3f CylinderPoint(const XrCompositionLayerCylinderKHR& c, float pitch, float b, float t) {
    float x = c.radius * std::sin(b), y = t, z = -c.radius * std::cos(b);
    return {c.pose.position.x + x, c.pose.position.y + y * std::cos(pitch) - z * std::sin(pitch),
            c.pose.position.z + y * std::sin(pitch) + z * std::cos(pitch)};
}

float CylinderHalfHeight(const XrCompositionLayerCylinderKHR& c) { return 0.5f * c.radius * c.centralAngle / c.aspectRatio; }

// Like ViewMargin, for a cylinder layer both eyes see where it is: the smallest margin, in tangent
// units, of points sampled densely along its top and bottom edges (the furthest out of any
// vertical line), worked out from the points' directions independently of the layer's maths.
float CurvedViewMargin(const XrCompositionLayerCylinderKHR& c, float pitch) {
    float margin = 1e9f;
    const int samples = 2000;
    for (int eye = 0; eye < 2; ++eye) {
        float eyeX = eye == 0 ? -g_eyeHalfIpd : g_eyeHalfIpd;
        const XrFovf& fov = kEyeFov[eye];
        for (int i = 0; i <= samples; ++i) {
            float b = c.centralAngle * ((float)i / samples - 0.5f);
            for (float t : {-CylinderHalfHeight(c), CylinderHalfHeight(c)}) {
                XrVector3f p = CylinderPoint(c, pitch, b, t);
                if (p.z >= 0.0f) return -1.0f;
                float tx = (p.x - eyeX) / -p.z, ty = p.y / -p.z;
                margin = std::fmin(margin, std::fmin(std::tan(fov.angleRight) - tx, tx - std::tan(fov.angleLeft)));
                margin = std::fmin(margin, std::fmin(std::tan(fov.angleUp) - ty, ty - std::tan(fov.angleDown)));
            }
        }
    }
    return margin;
}

bool SameSubImage(const XrSwapchainSubImage& a, const XrSwapchainSubImage& b) {
    return a.swapchain == b.swapchain && a.imageRect.offset.x == b.imageRect.offset.x && a.imageRect.offset.y == b.imageRect.offset.y &&
           a.imageRect.extent.width == b.imageRect.extent.width && a.imageRect.extent.height == b.imageRect.extent.height &&
           a.imageArrayIndex == b.imageArrayIndex;
}

// The right edge of a cylinder (at its middle height), seen from viewer: its horizontal angle.
float EdgeAngleFrom(const XrCompositionLayerCylinderKHR& c, float pitch, XrVector3f viewer) {
    XrVector3f edge = CylinderPoint(c, pitch, 0.5f * c.centralAngle, 0.0f);
    return std::atan2(edge.x - viewer.x, -(edge.z - viewer.z));
}

// Each eye's cylinder of a split frame: the eye's half (or own image), the same shape, moved apart.
void CheckEyeCylinders(const XrCompositionLayerQuad& quad, float eyeAspect, float radius, float separation) {
    CHECK(g_receivedTypes.size() == 2);
    if (g_received.size() != 2) return;
    for (int eye = 0; eye < 2; ++eye) {
        const XrCompositionLayerCylinderKHR& c = ReceivedCylinder(eye);
        CHECK(g_receivedTypes[eye] == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR && c.next == nullptr);
        CHECK(c.eyeVisibility == (eye == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT));
        CHECK(c.space == quad.space && c.layerFlags == quad.layerFlags);
        CHECK(Near(c.radius, radius) && Near(c.aspectRatio, eyeAspect));
        CHECK(Near(c.pose.position.x, (eye == 0 ? -0.5f : 0.5f) * separation));
        CHECK(Near(c.pose.position.z, quad.pose.position.z + radius, 1e-3f));
        // Seen from its own eye's place, each cylinder is the flat eye screen's field of view wide.
        float width = std::sqrt(Diagonal(quad.size) * Diagonal(quad.size) / (1.0f + 1.0f / (eyeAspect * eyeAspect)));
        XrVector3f eyeAt = {c.pose.position.x, 0.0f, 0.0f};
        CHECK(Near(EdgeAngleFrom(c, 0.0f, eyeAt), std::atan(0.5f * width / -quad.pose.position.z)));
    }
    const XrCompositionLayerCylinderKHR& l = ReceivedCylinder(0);
    const XrCompositionLayerCylinderKHR& r = ReceivedCylinder(1);
    CHECK(Near(l.centralAngle, r.centralAngle) && Near(l.pose.orientation.w, r.pose.orientation.w));
}

void TestCurvedEyeSwapchains(const Layer& layer, PFN_SetScreenCurve setScreenCurve) {
    std::printf("curved screen: the layer's own eye swapchains are shown as a cylinder per eye\n");
    CreateD3D11Session(layer, g_device);
    CreateGameSwapchain(layer, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    ID3D11Texture2D* left = MakeEyeTexture(g_device, 64, 32, 0x0a0b0c0d);
    ID3D11Texture2D* right = MakeEyeTexture(g_device, 64, 32, 0x01020304);
    const XrCompositionLayerQuad eyeQuad = MakeQuad(64, 32);  // the game plugin got the left eye's image
    layer.setOptions(0, 0.063f, 0);
    layer.renderEvent(kEyeSwapchains);
    CopyEyes(layer, left, right);
    setScreenCurve(0.5f);
    CHECK(Submit(layer.endFrame, eyeQuad) == XR_SUCCESS);
    CheckEyeCylinders(eyeQuad, 2.0f, 4.0f, 0.063f);
    if (g_received.size() == 2) {
        const XrSwapchainSubImage& l = ReceivedCylinder(0).subImage;
        const XrSwapchainSubImage& r = ReceivedCylinder(1).subImage;
        CHECK(l.swapchain != kSwapchain && r.swapchain != kSwapchain && l.swapchain != r.swapchain);
        CHECK(l.imageRect.extent.width == 64 && r.imageRect.extent.height == 32);
        CHECK(ShownTexel(l) == 0x0a0b0c0d && ShownTexel(r) == 0x01020304);
    }
    layer.renderEvent(kMono);
    CHECK(layer.destroySession(kSession) == XR_SUCCESS);
    left->Release();
    right->Release();
}

void TestCurvedScreenClamp(const Layer& layer, PFN_SetScreenCurve setScreenCurve) {
    std::printf("curved screen: a cylinder wider than the headset shows is shrunk to fit, radius and aspect kept\n");
    layer.renderEvent(kMono);
    setScreenCurve(1.0f);
    LS3D_Stats before = ReadStats(layer.getStats);
    XrCompositionLayerQuad huge = MakeScreen(1600, 900, 150.0f);
    CHECK(Submit(layer.endFrame, huge) == XR_SUCCESS);
    CHECK(g_receivedTypes.size() == 1 && g_receivedTypes[0] == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR);
    if (g_received.size() == 1) {
        const XrCompositionLayerCylinderKHR& c = ReceivedCylinder(0);
        CHECK(Near(c.radius, 2.0f) && Near(c.aspectRatio, 16.0f / 9.0f));
        float margin = CurvedViewMargin(c, 0.0f);
        CHECK(margin >= -1e-4f && margin < 1e-3f);  // inside, with the outermost point on the view's edge
    }
    LS3D_Stats after = ReadStats(layer.getStats);
    CHECK(after.screenClamps - before.screenClamps == 1);

    std::printf("curved screen: a cylinder that fits is left alone\n");
    XrCompositionLayerQuad modest = MakeScreen(1600, 900, 40.0f);
    CHECK(Submit(layer.endFrame, modest) == XR_SUCCESS);
    if (g_received.size() == 1) {
        const XrCompositionLayerCylinderKHR& c = ReceivedCylinder(0);
        CHECK(Near(c.centralAngle, 2.0f * std::atan(0.5f * modest.size.width / 2.0f)));  // the full size
        CHECK(CurvedViewMargin(c, 0.0f) > 0.0f);
    }
    CHECK(ReadStats(layer.getStats).screenClamps == after.screenClamps);

    std::printf("curved screen: a curved screen tilted 20 degrees up is shrunk to fit too\n");
    const float pitch = 20.0f * kPi / 180.0f;
    XrCompositionLayerQuad tilted = MakeScreen(1600, 900, 120.0f, pitch);
    CHECK(Submit(layer.endFrame, tilted) == XR_SUCCESS);
    if (g_received.size() == 1) {
        float margin = CurvedViewMargin(ReceivedCylinder(0), pitch);
        CHECK(margin >= -1e-4f && margin < 1e-3f);
    }
    CHECK(ReadStats(layer.getStats).screenClamps - after.screenClamps == 1);

    std::printf("curved screen: each eye's cylinder of a split frame is shrunk the same way\n");
    layer.setOptions(0, 0.063f, 1);
    layer.renderEvent(kWide);
    XrCompositionLayerQuad wide = MakeScreen(2560, 720, 150.0f);
    CHECK(Submit(layer.endFrame, wide) == XR_SUCCESS);
    CHECK(g_receivedTypes.size() == 2 && g_receivedTypes[0] == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR);
    if (g_received.size() == 2) {
        const XrCompositionLayerCylinderKHR& l = ReceivedCylinder(0);
        const XrCompositionLayerCylinderKHR& r = ReceivedCylinder(1);
        CHECK(Near(l.centralAngle, r.centralAngle) && Near(l.aspectRatio, 16.0f / 9.0f));
        // Moved by the eye's own offset, each eye sees its cylinder as the head sees the centred one.
        XrCompositionLayerCylinderKHR centred = l;
        centred.pose.position.x += g_eyeHalfIpd;
        CHECK(CurvedViewMargin(centred, 0.0f) >= -1e-4f);
    }
    CHECK(ReadStats(layer.getStats).screenClamps - after.screenClamps == 2);
    layer.renderEvent(kMono);
    layer.setOptions(0, 0.063f, 0);
}

void TestCurvedScreen(const Layer& layer, PFN_SetScreenCurve setScreenCurve) {
    // Today's flat frames, to compare with once the curve is back at 0.
    layer.setOptions(0, 0.063f, 0);
    layer.renderEvent(kMono);
    setScreenCurve(0.0f);
    XrCompositionLayerQuad screen = MakeScreen(1600, 900, 60.0f);
    screen.layerFlags = 0x2;
    XrCompositionLayerQuad wide = MakeScreen(2560, 720, 60.0f);  // the game plugin sizes its quad for both eyes
    layer.renderEvent(kWide);
    CHECK(Submit(layer.endFrame, wide) == XR_SUCCESS);
    std::vector<std::vector<unsigned char>> flatWide = g_received;
    layer.renderEvent(kMono);

    std::printf("curved screen: a 2D frame becomes one cylinder for both eyes, its middle where the game put the screen\n");
    setScreenCurve(0.5f);
    LS3D_Stats before = ReadStats(layer.getStats);
    CHECK(Submit(layer.endFrame, screen) == XR_SUCCESS);
    CHECK(g_receivedTypes.size() == 1 && g_receivedTypes[0] == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR);
    if (g_received.size() == 1) {
        const XrCompositionLayerCylinderKHR& c = ReceivedCylinder(0);
        CHECK(c.next == nullptr && c.layerFlags == 0x2 && c.space == kSpace && c.eyeVisibility == XR_EYE_VISIBILITY_BOTH);
        CHECK(SameSubImage(c.subImage, screen.subImage));
        CHECK(Near(c.pose.orientation.w, 1.0f) && Near(c.pose.orientation.x, 0.0f));
        CHECK(Near(c.radius, 4.0f));  // the screen's 2 m distance / 50%
        CHECK(Near(c.aspectRatio, 1600.0f / 900.0f));
        XrVector3f middle = CylinderPoint(c, 0.0f, 0.0f, 0.0f);
        CHECK(Near(middle.x, 0.0f) && Near(middle.y, 0.0f) && Near(middle.z, -2.0f));
        // Its edges are where the flat screen's are, as seen from the head.
        CHECK(Near(EdgeAngleFrom(c, 0.0f, {0.0f, 0.0f, 0.0f}), std::atan(0.5f * screen.size.width / 2.0f)));
        CHECK(c.centralAngle > 0.0f && c.centralAngle < 2.0f * std::atan(0.5f * screen.size.width / 2.0f));
    }
    CHECK(ReadStats(layer.getStats).screenClamps == before.screenClamps);
    CHECK(StatusOf(layer).find("-> shown as [cylinder eyes=0 rect=1600x900 r=4.00m angle=") != std::string::npos);

    std::printf("curved screen: at 100%% the cylinder is centred on the head, exactly the flat screen's field of view wide\n");
    setScreenCurve(1.0f);
    CHECK(Submit(layer.endFrame, screen) == XR_SUCCESS);
    if (g_received.size() == 1) {
        const XrCompositionLayerCylinderKHR& c = ReceivedCylinder(0);
        CHECK(Near(c.radius, 2.0f) && Near(c.pose.position.z, 0.0f) && Near(c.pose.position.y, 0.0f));
        CHECK(Near(c.centralAngle, 2.0f * std::atan(0.5f * screen.size.width / 2.0f)));
        CHECK(Near(CylinderHalfHeight(c) * 2.0f, c.radius * c.centralAngle * 900.0f / 1600.0f));
    }

    std::printf("curved screen: a screen tilted up gives a cylinder tilted the same way, through the same middle\n");
    const float pitch = 10.0f * kPi / 180.0f;
    XrCompositionLayerQuad tilted = MakeScreen(1600, 900, 60.0f, pitch);
    setScreenCurve(0.5f);
    CHECK(Submit(layer.endFrame, tilted) == XR_SUCCESS);
    if (g_received.size() == 1) {
        const XrCompositionLayerCylinderKHR& c = ReceivedCylinder(0);
        CHECK(Near(c.pose.orientation.x, tilted.pose.orientation.x) && Near(c.pose.orientation.w, tilted.pose.orientation.w));
        // The axis is 4 m from the screen towards the head: 2 m behind the head, on the screen's normal.
        CHECK(Near(c.pose.position.y, -tilted.pose.position.y) && Near(c.pose.position.z, -tilted.pose.position.z));
        XrVector3f middle = CylinderPoint(c, pitch, 0.0f, 0.0f);
        CHECK(Near(middle.y, tilted.pose.position.y) && Near(middle.z, tilted.pose.position.z));
    }

    std::printf("curved screen: a wide stereo frame becomes a cylinder per eye, apart by the eye separation\n");
    layer.renderEvent(kWide);
    CHECK(Submit(layer.endFrame, wide) == XR_SUCCESS);
    CheckEyeCylinders(wide, 16.0f / 9.0f, 4.0f, 0.063f);
    if (g_received.size() == 2) {
        CHECK(SameSubImage(ReceivedCylinder(0).subImage, {kSwapchain, {{0, 0}, {1280, 720}}, 0}));
        CHECK(SameSubImage(ReceivedCylinder(1).subImage, {kSwapchain, {{1280, 0}, {1280, 720}}, 0}));
    }
    CHECK(StatusOf(layer).find("-> shown as [cylinder eyes=1 rect=1280x720 r=4.00m") != std::string::npos);

    std::printf("curved screen: with automatic IPD the eye cylinders are the headset's eye distance apart\n");
    layer.setOptions(0, 0.063f, 1);
    CHECK(Submit(layer.endFrame, wide) == XR_SUCCESS);
    CheckEyeCylinders(wide, 16.0f / 9.0f, 4.0f, 2.0f * g_eyeHalfIpd);

    std::printf("curved screen: a squeezed frame keeps the game's screen shape\n");
    layer.setOptions(0, 0.063f, 0);
    layer.renderEvent(kStereo);
    XrCompositionLayerQuad squeezed = MakeScreen(3440, 1440, 60.0f);
    CHECK(Submit(layer.endFrame, squeezed) == XR_SUCCESS);
    CheckEyeCylinders(squeezed, 3440.0f / 1440.0f, 4.0f, 0.063f);
    if (g_received.size() == 2) CHECK(ReceivedCylinder(1).subImage.imageRect.offset.x == 1720);

    std::printf("curved screen: projection mode shows cylinders too, each moved by its eye's own offset\n");
    layer.setOptions(1, 0.063f, 0);
    layer.renderEvent(kWide);
    CHECK(Submit(layer.endFrame, wide) == XR_SUCCESS);
    CheckEyeCylinders(wide, 16.0f / 9.0f, 4.0f, 2.0f * g_eyeHalfIpd);
    layer.setOptions(0, 0.063f, 0);

    std::printf("curved screen: an immersive frame is still one projection layer\n");
    layer.renderEvent(kImmersive);
    CHECK(Submit(layer.endFrame, MakeQuad(2880, 1440)) == XR_SUCCESS);
    CHECK(g_receivedTypes.size() == 1 && g_receivedTypes[0] == XR_TYPE_COMPOSITION_LAYER_PROJECTION);

    std::printf("curved screen: quads already limited to one eye are left alone\n");
    layer.renderEvent(kMono);
    XrCompositionLayerQuad leftOnly = screen;
    leftOnly.eyeVisibility = XR_EYE_VISIBILITY_LEFT;
    CHECK(Submit(layer.endFrame, leftOnly) == XR_SUCCESS);
    CHECK(g_received.size() == 1 && std::memcmp(g_received[0].data(), &leftOnly, sizeof(leftOnly)) == 0);

    TestCurvedScreenClamp(layer, setScreenCurve);

    std::printf("curved screen: back at 0 every frame is exactly what it was before\n");
    setScreenCurve(0.0f);
    layer.renderEvent(kMono);
    CHECK(Submit(layer.endFrame, screen) == XR_SUCCESS);
    CHECK(g_received.size() == 1 && std::memcmp(g_received[0].data(), &screen, sizeof(screen)) == 0);
    layer.renderEvent(kWide);
    CHECK(Submit(layer.endFrame, wide) == XR_SUCCESS);
    CHECK(g_received == flatWide);
    layer.renderEvent(kMono);

    TestCurvedEyeSwapchains(layer, setScreenCurve);
    setScreenCurve(0.0f);
}

// ---- immersive frames ----

void TestRecommendedEyeSize(const Layer& layer, PFN_GetRecommendedEyeSize getRecommended) {
    std::printf("recommended eye size: unknown without a session\n");
    int width = -1, height = -1;
    CHECK(getRecommended(&width, &height) == 0 && width == -1 && height == -1);

    std::printf("recommended eye size: the runtime's, recorded when the session is created (the larger eye)\n");
    CreateD3D11Session(layer, g_device);
    CHECK(getRecommended(&width, &height) == 1);
    CHECK(width == (int)kRecommendedWidth && height == (int)kRecommendedHeight);
    CHECK(g_viewConfigurationSystem == 1);  // the session's system

    std::printf("recommended eye size: unknown again once the session is destroyed\n");
    CHECK(layer.destroySession(kSession) == XR_SUCCESS);
    CHECK(getRecommended(&width, &height) == 0);
}

const XrCompositionLayerProjection& ReceivedProjection(size_t i) {
    return *reinterpret_cast<const XrCompositionLayerProjection*>(g_received[i].data());
}

uint64_t ProjectionFallbacks(PFN_GetCounters getCounters) {
    uint64_t fallbacks = 0;
    getCounters(nullptr, nullptr, &fallbacks, nullptr);
    return fallbacks;
}

// Each view is the located eye's own: its asymmetric field of view and its position.
void CheckImmersiveViews() {
    CHECK(g_receivedViews.size() == 2);
    if (g_receivedViews.size() != 2) return;
    for (int eye = 0; eye < 2; ++eye) {
        const XrCompositionLayerProjectionView& v = g_receivedViews[eye];
        CHECK(v.type == XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW);
        CHECK(SameFov(v.fov, kEyeFov[eye]));
        CHECK(Near(v.pose.position.x, eye == 0 ? -g_eyeHalfIpd : g_eyeHalfIpd) && Near(v.pose.orientation.w, 1.0f));
    }
}

void TestImmersive(const Layer& layer, PFN_GetCounters getCounters) {
    std::printf("immersive: a frame becomes one projection layer with each eye's located view, in the quad's space\n");
    layer.setOptions(0, 0.063f, 1);  // the screen's split settings play no part
    layer.renderEvent(kMono);
    XrCompositionLayerQuad frame = MakeQuad(2880, 1440);
    frame.layerFlags = 0x2;
    CHECK(Submit(layer.endFrame, frame) == XR_SUCCESS);  // a menu frame: locates the eye views
    layer.renderEvent(kImmersive);
    LS3D_Stats before = ReadStats(layer.getStats);
    uint64_t fallbacks = ProjectionFallbacks(getCounters);
    CHECK(Submit(layer.endFrame, frame) == XR_SUCCESS);
    CHECK(g_receivedTypes.size() == 1 && g_receivedTypes[0] == XR_TYPE_COMPOSITION_LAYER_PROJECTION);
    if (g_received.size() == 1) {
        const XrCompositionLayerProjection& p = ReceivedProjection(0);
        CHECK(p.space == kSpace && p.layerFlags == 0x2 && p.viewCount == 2);
    }
    CheckImmersiveViews();
    if (g_receivedViews.size() == 2) {
        for (int eye = 0; eye < 2; ++eye) {
            const XrSwapchainSubImage& image = g_receivedViews[eye].subImage;
            CHECK(image.swapchain == kSwapchain && image.imageRect.offset.x == eye * 1440);
            CHECK(image.imageRect.extent.width == 1440 && image.imageRect.extent.height == 1440);
        }
    }
    LS3D_Stats after = ReadStats(layer.getStats);
    CHECK(after.immersiveFrames - before.immersiveFrames == 1);
    CHECK(after.screenClamps == before.screenClamps);
    CHECK(ProjectionFallbacks(getCounters) == fallbacks);
    CHECK(StatusOf(layer).find("shown as [projection views=2 rect=1440x1440 fov=-51.6/40.1/45.8/-48.7]") != std::string::npos);

    std::printf("immersive: the mark lasts; with tracking lost the cached views are kept\n");
    g_viewsValid = false;
    CHECK(Submit(layer.endFrame, frame) == XR_SUCCESS);
    CHECK(g_receivedTypes.size() == 1 && g_receivedTypes[0] == XR_TYPE_COMPOSITION_LAYER_PROJECTION);
    CheckImmersiveViews();
    g_viewsValid = true;

    std::printf("immersive: quads already limited to one eye are left alone\n");
    XrCompositionLayerQuad leftOnly = frame;
    leftOnly.eyeVisibility = XR_EYE_VISIBILITY_LEFT;
    CHECK(Submit(layer.endFrame, leftOnly) == XR_SUCCESS);
    CHECK(g_received.size() == 1 && std::memcmp(g_received[0].data(), &leftOnly, sizeof(leftOnly)) == 0);

    std::printf("immersive: without eye views this session, a screen per eye (wide quads) and a projection fallback\n");
    CHECK(layer.destroySession(kSession) == XR_SUCCESS);  // empties the eye views
    g_viewsValid = false;
    CHECK(Submit(layer.endFrame, frame) == XR_SUCCESS);
    CHECK(g_receivedTypes.size() == 2 && g_receivedTypes[0] == XR_TYPE_COMPOSITION_LAYER_QUAD);
    if (g_received.size() == 2) {
        const XrCompositionLayerQuad& left = ReceivedQuad(0);
        CHECK(left.eyeVisibility == XR_EYE_VISIBILITY_LEFT && ReceivedQuad(1).eyeVisibility == XR_EYE_VISIBILITY_RIGHT);
        CHECK(left.subImage.imageRect.extent.width == 1440 && ReceivedQuad(1).subImage.imageRect.offset.x == 1440);
        CHECK(Near(left.size.width / left.size.height, 1.0f) && Near(Diagonal(left.size), Diagonal(frame.size)));
    }
    CHECK(ProjectionFallbacks(getCounters) - fallbacks == 1);
    g_viewsValid = true;

    std::printf("immersive: a mono mark returns to passing frames through\n");
    layer.renderEvent(kMono);
    CHECK(Submit(layer.endFrame, frame) == XR_SUCCESS);
    CHECK(g_received.size() == 1 && std::memcmp(g_received[0].data(), &frame, sizeof(frame)) == 0);
}

void TestImmersiveEyeSwapchains(const Layer& layer) {
    std::printf("immersive: eye images in the layer's own swapchains become the projection layer's views\n");
    CreateD3D11Session(layer, g_device);
    CreateGameSwapchain(layer, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    ID3D11Texture2D* left = MakeEyeTexture(g_device, 48, 40, 0x10203040);
    ID3D11Texture2D* right = MakeEyeTexture(g_device, 48, 40, 0x50607080);
    const XrCompositionLayerQuad eyeQuad = MakeQuad(48, 40);  // the game plugin got the left eye
    layer.renderEvent(kImmersiveEyeSwapchains);
    CopyEyes(layer, left, right);
    LS3D_Stats before = ReadStats(layer.getStats);
    CHECK(Submit(layer.endFrame, eyeQuad) == XR_SUCCESS);  // the new session's views are located first
    CHECK(g_receivedTypes.size() == 1 && g_receivedTypes[0] == XR_TYPE_COMPOSITION_LAYER_PROJECTION);
    CheckImmersiveViews();
    if (g_receivedViews.size() == 2) {
        const XrSwapchainSubImage& l = g_receivedViews[0].subImage;
        const XrSwapchainSubImage& r = g_receivedViews[1].subImage;
        CHECK(l.swapchain != kSwapchain && r.swapchain != kSwapchain && l.swapchain != r.swapchain);
        CHECK(l.imageRect.offset.x == 0 && l.imageRect.extent.width == 48 && r.imageRect.extent.height == 40);
        CHECK(ShownTexel(l) == 0x10203040 && ShownTexel(r) == 0x50607080);
    }
    LS3D_Stats after = ReadStats(layer.getStats);
    CHECK(after.eyeSwapchainFrames - before.eyeSwapchainFrames == 1);
    CHECK(after.immersiveFrames - before.immersiveFrames == 1);

    std::printf("immersive: side-by-side immersive frames free the eye swapchains\n");
    int destroyed = g_swapchainsDestroyed;
    layer.renderEvent(kImmersive);
    CHECK(g_swapchainsDestroyed - destroyed == 2);
    layer.renderEvent(kMono);
    CHECK(layer.destroySession(kSession) == XR_SUCCESS);
    left->Release();
    right->Release();
}

void TestCylinderFallback(const XrNegotiateApiLayerRequest& request, const Layer& layer, PFN_SetScreenCurve setScreenCurve,
                          PFN_HasCylinderLayers hasCylinderLayers) {
    std::printf("instance creation: a runtime without XR_KHR_composition_layer_cylinder gets only the refresh rate extension added\n");
    g_runtimeHasCylinder = false;
    int creations = g_instanceCreations;
    XrInstance instance = nullptr;
    CHECK(CreateInstanceThroughLayer(request, &instance) == XR_SUCCESS && instance == kInstance);
    CHECK(g_instanceCreations - creations == 2);  // both, then refresh rate alone
    CHECK(g_instanceExtensions.size() == 2 && g_instanceExtensions[1] == "XR_FB_display_refresh_rate");
    CHECK(hasCylinderLayers() == 0);

    std::printf("curved screen: without the extension screens stay flat quads, whatever the curve\n");
    setScreenCurve(1.0f);
    layer.setOptions(0, 0.063f, 0);
    layer.renderEvent(kMono);
    XrCompositionLayerQuad screen = MakeScreen(1600, 900, 60.0f);
    CHECK(Submit(layer.endFrame, screen) == XR_SUCCESS);
    CHECK(g_received.size() == 1 && std::memcmp(g_received[0].data(), &screen, sizeof(screen)) == 0);
    layer.renderEvent(kWide);
    CHECK(Submit(layer.endFrame, MakeScreen(2560, 720, 60.0f)) == XR_SUCCESS);
    CHECK(g_receivedTypes.size() == 2 && g_receivedTypes[0] == XR_TYPE_COMPOSITION_LAYER_QUAD &&
          g_receivedTypes[1] == XR_TYPE_COMPOSITION_LAYER_QUAD);
    layer.renderEvent(kMono);

    std::printf("instance creation: a runtime with neither extension gets the game's request unchanged\n");
    g_runtimeHasRefreshRate = false;
    creations = g_instanceCreations;
    CHECK(CreateInstanceThroughLayer(request, &instance) == XR_SUCCESS && instance == kInstance);
    CHECK(g_instanceCreations - creations == 4);  // both, each alone, then the game's own
    CHECK(g_instanceExtensions.size() == 1 && g_instanceExtensions[0] == "XR_KHR_D3D11_enable");
    CHECK(hasCylinderLayers() == 0);

    g_runtimeHasRefreshRate = true;
    g_runtimeHasCylinder = true;
    setScreenCurve(0.0f);
}

void TestRefreshRateFallback(const XrNegotiateApiLayerRequest& request, const Layer& layer, PFN_xrWaitFrame waitFrame) {
    std::printf("instance creation: a runtime without XR_FB_display_refresh_rate gets only the cylinder extension added\n");
    g_runtimeHasRefreshRate = false;
    int creations = g_instanceCreations;
    XrInstance instance = nullptr;
    CHECK(CreateInstanceThroughLayer(request, &instance) == XR_SUCCESS && instance == kInstance);
    CHECK(g_instanceCreations - creations == 3);  // both, refresh rate alone, cylinder alone
    CHECK(g_instanceExtensions.size() == 2 && g_instanceExtensions[0] == "XR_KHR_D3D11_enable" &&
          g_instanceExtensions[1] == "XR_KHR_composition_layer_cylinder");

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

// ---- frame breakdown and GPU timing ----

// A GPU whose answers the test decides: each timestamp records the test's clock (in ns), and
// results are ready only once the test says the GPU got there.
class ScriptedQueries : public GpuQueries {
public:
    int64_t clock = 0;
    bool ready = false;
    int disjointSlot = -1;  // this slot's results come back disjoint
    int reads = 0;

    void BeginFrame(int) override {}
    void Stamp(int slot, int point) override { stamped_[slot][point] = clock; }
    void EndFrame(int) override {}
    GpuQueryResult TryRead(int slot, FrameMarks& marks, uint64_t* frequency) override {
        ++reads;
        if (!ready) return GpuQueryResult::NotReady;
        if (slot == disjointSlot) return GpuQueryResult::Disjoint;
        for (int point = 0; point < kPointCount; ++point) {
            if (marks.Has(point)) marks.stamps[point] = stamped_[slot][point];
        }
        *frequency = 1000000000;  // ticks are nanoseconds
        return GpuQueryResult::Ready;
    }

private:
    int64_t stamped_[GpuTimer::kSlots][kPointCount] = {};
};

// Ends the previous frame and marks a new one on the scripted GPU: 1 us to the eyes, 2 us per
// eye, then 3 us until the next frame's submit (8 us per frame).
void ScriptedFrame(GpuTimer& timer, ScriptedQueries& gpu, bool repeatEyesBegin = false, int64_t slowNs = 0) {
    timer.FrameBoundary(slowNs);
    gpu.clock += 1000;
    timer.Mark(kEyesBegin);
    if (repeatEyesBegin) timer.Mark(kEyesBegin);
    gpu.clock += 2000;
    timer.Mark(kEyesMid);
    gpu.clock += 2000;
    timer.Mark(kEyesEnd);
    gpu.clock += 3000;
}

void TestGpuTimerRing() {
    std::printf("GPU timing: results the GPU hasn't delivered are skipped without waiting, then read in order\n");
    ScriptedQueries gpu;
    GpuTotals totals;
    GpuTimer timer(gpu, totals);
    for (int i = 0; i < 4; ++i) ScriptedFrame(timer, gpu);  // slots 0-2 ended, slot 3 open
    CHECK(gpu.reads == 3);  // one try per submit: it stops at the oldest slot that isn't ready
    CHECK(totals.chain.all.frames == 0 && totals.late == 0);
    gpu.ready = true;
    ScriptedFrame(timer, gpu);  // ends slot 3: all four frames are read now
    const SegmentTotals& all = totals.chain.all;
    CHECK(all.frames == 4 && totals.late == 0 && totals.disjoint == 0 && totals.chain.irregular == 0);
    CHECK(all.segmentNs[kFrameStart] == 4 * 1000);
    CHECK(all.segmentNs[kEyesBegin] == 4 * 2000 && all.segmentNs[kEyesMid] == 4 * 2000);
    CHECK(all.segmentNs[kEyesEnd] == 4 * 3000);
    CHECK(all.segmentNs[kPresentBegin] == 0);
    CHECK(totals.chain.slow.frames == 0);  // no threshold given

    std::printf("GPU timing: a GPU further behind than the ring gives frames up as late instead of stalling\n");
    gpu.ready = false;
    for (int i = 0; i < 6; ++i) ScriptedFrame(timer, gpu);  // the 4th, 5th and 6th submits need a pending slot
    CHECK(totals.late == 3 && totals.chain.all.frames == 4);

    std::printf("GPU timing: a disjoint frame is dropped, the others count\n");
    ScriptedQueries gpu2;
    gpu2.ready = true;
    gpu2.disjointSlot = 1;
    GpuTotals totals2;
    GpuTimer timer2(gpu2, totals2);
    for (int i = 0; i < 4; ++i) ScriptedFrame(timer2, gpu2);  // slots 0, 1, 2 ended and read
    CHECK(totals2.disjoint == 1 && totals2.chain.all.frames == 2);

    std::printf("frame breakdown: a repeated mark, marks out of order or a pause leave the frame out\n");
    ScriptedFrame(timer2, gpu2, true);  // ends slot 3, opens slot 0 with EyesBegin twice
    ScriptedFrame(timer2, gpu2);
    CHECK(totals2.chain.irregular == 1 && totals2.chain.all.frames == 3);
    ChainTotals chain;
    FrameMarks marks;
    marks.Set(kFrameStart, 0);
    marks.Set(kEyesBegin, 500);
    marks.Set(kEyesEnd, 400);
    marks.Set(kFrameEnd, 1000);
    AddFrame(chain, marks, 1.0, 0);
    CHECK(chain.irregular == 1 && chain.all.frames == 0);
    marks.Clear();
    marks.Set(kFrameStart, 0);
    marks.Set(kFrameEnd, 2000000000);  // 2 s
    AddFrame(chain, marks, 1.0, 0);
    CHECK(chain.irregular == 1 && chain.all.frames == 0);

    std::printf("frame breakdown: frames over the slow threshold also get their own breakdown\n");
    ScriptedQueries gpu3;
    gpu3.ready = true;
    GpuTotals totals3;
    GpuTimer timer3(gpu3, totals3);
    ScriptedFrame(timer3, gpu3);
    ScriptedFrame(timer3, gpu3, false, 9000);  // the 8 us frame is under 9 us
    ScriptedFrame(timer3, gpu3, false, 7000);  // and over 7 us
    CHECK(totals3.chain.all.frames == 2 && totals3.chain.slow.frames == 1);
    CHECK(totals3.chain.slow.segmentNs[kEyesEnd] == 3000);
}

void TestD3D11Queries() {
    std::printf("GPU timing: Direct3D 11 timestamp queries (WARP) deliver frames, read without blocking\n");
    std::string why;
    std::unique_ptr<GpuQueries> queries = CreateD3D11Queries(g_device, &why);
    CHECK(queries != nullptr);
    if (!queries) {
        std::printf("  %s\n", why.c_str());
        return;
    }
    GpuTotals totals;
    GpuTimer timer(*queries, totals);
    ID3D11Texture2D* source = MakeEyeTexture(g_device, 256, 256, 0x11223344);
    ID3D11Texture2D* copy = MakeEyeTexture(g_device, 256, 256, 0);
    for (int i = 0; i < 200 && totals.chain.all.frames.load() < 3; ++i) {
        timer.FrameBoundary(0);
        timer.Mark(kEyesBegin);
        g_context->CopyResource(copy, source);
        timer.Mark(kEyesEnd);
        g_context->Flush();
        Sleep(1);
    }
    CHECK(totals.chain.all.frames >= 3 && totals.chain.irregular == 0);
    source->Release();
    copy->Release();
}

typedef int (*PFN_GetFrameSegments)(int, double*, int);

// Timing events of the plugin, in the order it issues them within a frame (see frame_timing.h).
const int kEvEyesBegin = 0x4C533310, kEvEyesEnd = 0x4C533311, kEvSubmit = 0x4C533312, kEvEyesMid = 0x4C533313;
const int kEvSubmitBegin = 0x4C533314, kEvMirrorBegin = 0x4C533315, kEvMirrorEnd = 0x4C533316;
const int kEvGogglesEnd = 0x4C533317, kEvPresentBegin = 0x4C533318, kEvPresentEnd = 0x4C533319;
const int kEvUpdateBegin = 0x4C53331A;

void Mark(const Layer& layer, int eventId) { layer.renderEventAndData(eventId, QpcData(QpcNow())); }

// One stereo frame after a submit, as the plugin marks it, with presentMs in the present and 2 ms
// in the left eye; ends with the next submit. swapEyes marks the eyes in the wrong order.
void MarkedFrame(const Layer& layer, bool swapEyes, DWORD presentMs = 2) {
    Mark(layer, kEvGogglesEnd);
    Mark(layer, kEvPresentBegin);
    Sleep(presentMs);
    Mark(layer, kEvPresentEnd);
    Mark(layer, kEvUpdateBegin);
    Mark(layer, swapEyes ? kEvEyesMid : kEvEyesBegin);
    Sleep(2);
    Mark(layer, swapEyes ? kEvEyesBegin : kEvEyesMid);
    Mark(layer, kEvEyesEnd);
    Mark(layer, kEvSubmitBegin);
    Mark(layer, kEvMirrorBegin);
    Mark(layer, kEvMirrorEnd);
    Mark(layer, kEvSubmit);
}

double SegmentSum(const double* after, const double* before) {
    double sum = 0.0;
    for (int s = 0; s < kSegmentCount; ++s) sum += after[s] - before[s];
    return sum;
}

void TestFrameBreakdown(const Layer& layer, PFN_GetFrameSegments getSegments) {
    std::printf("frame breakdown: the render thread's segments between the plugin's marks add up to the frame\n");
    CHECK(getSegments(kClockRenderThread, nullptr, 0) == kSegmentCount);
    double before[kSegmentCount] = {}, after[kSegmentCount] = {};
    Mark(layer, kEvSubmit);  // a fresh frame, whatever the earlier tests left open
    LS3D_Stats s0 = ReadStats(layer.getStats);
    getSegments(kClockRenderThread, before, kSegmentCount);
    MarkedFrame(layer, false);
    LS3D_Stats s1 = ReadStats(layer.getStats);
    getSegments(kClockRenderThread, after, kSegmentCount);
    CHECK(s1.rtTimedFrames - s0.rtTimedFrames == 1 && s1.rtIrregularFrames == s0.rtIrregularFrames);
    CHECK(after[kPresentBegin] - before[kPresentBegin] >= 1.5);
    CHECK(after[kEyesBegin] - before[kEyesBegin] >= 1.5);
    CHECK(std::fabs(SegmentSum(after, before) - (s1.rtFrameMs - s0.rtFrameMs)) < 0.01);

    std::printf("frame breakdown: a frame with its marks out of order is left out\n");
    MarkedFrame(layer, true);
    LS3D_Stats s2 = ReadStats(layer.getStats);
    CHECK(s2.rtIrregularFrames - s1.rtIrregularFrames == 1 && s2.rtTimedFrames == s1.rtTimedFrames);

    std::printf("frame breakdown: a frame over 1.5 headset periods also counts in the slow frames' breakdown\n");
    CHECK(s2.displayPeriodMs > 0.0);  // known from the xrWaitFrame tests: 8.33 ms
    getSegments(kClockRenderThreadSlow, before, kSegmentCount);
    MarkedFrame(layer, false, 20);
    LS3D_Stats s3 = ReadStats(layer.getStats);
    getSegments(kClockRenderThreadSlow, after, kSegmentCount);
    CHECK(s3.rtSlowFrames - s2.rtSlowFrames >= 1);
    CHECK(after[kPresentBegin] - before[kPresentBegin] >= 15.0);

    std::printf("GPU timing: a Direct3D 11 session gets GPU frame breakdowns through the render events\n");
    CreateD3D11Session(layer, g_device);
    LS3D_Stats g0 = ReadStats(layer.getStats);
    CHECK(g0.gpuTimingState == 1);
    getSegments(kClockGpu, before, kSegmentCount);
    for (int i = 0; i < 100 && ReadStats(layer.getStats).gpuTimedFrames - g0.gpuTimedFrames < 2; ++i) {
        MarkedFrame(layer, false);
        g_context->Flush();  // Unity's present does this in the game
    }
    LS3D_Stats g1 = ReadStats(layer.getStats);
    getSegments(kClockGpu, after, kSegmentCount);
    CHECK(g1.gpuTimedFrames - g0.gpuTimedFrames >= 2 && g1.gpuIrregularFrames == g0.gpuIrregularFrames);
    CHECK(SegmentSum(after, before) > 0.0);
    CHECK(layer.destroySession(kSession) == XR_SUCCESS);
    CHECK(ReadStats(layer.getStats).gpuTimingState == 0);

    std::printf("GPU timing: unavailable without a Direct3D 11 session, and the status says why\n");
    XrBaseInStructure vulkanBinding = {(XrStructureType)1000025000, nullptr};
    XrSessionCreateInfo vulkanSession = {XR_TYPE_SESSION_CREATE_INFO, &vulkanBinding, 0, 1};
    XrSession session = nullptr;
    CHECK(layer.createSession(kInstance, &vulkanSession, &session) == XR_SUCCESS);
    CHECK(ReadStats(layer.getStats).gpuTimingState == 2);
    CHECK(StatusOf(layer).find("GPU timing unavailable") != std::string::npos);
    LS3D_Stats v0 = ReadStats(layer.getStats);
    MarkedFrame(layer, false);
    CHECK(ReadStats(layer.getStats).gpuTimedFrames == v0.gpuTimedFrames);
    CHECK(layer.destroySession(kSession) == XR_SUCCESS);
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
    auto getFrameSegments = reinterpret_cast<PFN_GetFrameSegments>(GetProcAddress(dll, "LS3D_GetFrameSegments"));
    auto getEyeViews = reinterpret_cast<PFN_GetEyeViews>(GetProcAddress(dll, "LS3D_GetEyeViews"));
    auto getRecommended = reinterpret_cast<PFN_GetRecommendedEyeSize>(GetProcAddress(dll, "LS3D_GetRecommendedEyeSize"));
    auto getCounters = reinterpret_cast<PFN_GetCounters>(GetProcAddress(dll, "LS3D_GetCounters"));
    auto setScreenCurve = reinterpret_cast<PFN_SetScreenCurve>(GetProcAddress(dll, "LS3D_SetScreenCurve"));
    auto hasCylinderLayers = reinterpret_cast<PFN_HasCylinderLayers>(GetProcAddress(dll, "LS3D_HasCylinderLayers"));
    CHECK(negotiate && isActive && setOptions && getRenderEventFunc && getStatus && getStats && getRenderEventAndDataFunc &&
          getFrameSegments && getEyeViews && getRecommended && getCounters && setScreenCurve && hasCylinderLayers);
    if (!negotiate || !isActive || !setOptions || !getRenderEventFunc || !getStatus || !getStats ||
        !getRenderEventAndDataFunc || !getFrameSegments || !getEyeViews || !getRecommended || !getCounters || !setScreenCurve ||
        !hasCylinderLayers) {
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

    std::printf("instance creation: the layer adds XR_FB_display_refresh_rate and XR_KHR_composition_layer_cylinder to the game's extensions\n");
    XrInstance instance = nullptr;
    CHECK(hasCylinderLayers() == 0);
    CHECK(CreateInstanceThroughLayer(request, &instance) == XR_SUCCESS);
    CHECK(instance == kInstance);
    CHECK(isActive() == 1);
    CHECK(g_instanceCreations == 1 && g_instanceExtensions.size() == 3);
    if (g_instanceExtensions.size() == 3)
        CHECK(g_instanceExtensions[0] == "XR_KHR_D3D11_enable" && g_instanceExtensions[1] == "XR_FB_display_refresh_rate" &&
              g_instanceExtensions[2] == "XR_KHR_composition_layer_cylinder");
    CHECK(hasCylinderLayers() == 1);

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

    std::printf("eye views: none before the first frame\n");
    XrFovf eyeFov[2] = {};
    XrPosef eyePose[2] = {};
    CHECK(getEyeViews(eyeFov, eyePose) == 0);

    std::printf("mono frames pass through\n");
    XrCompositionLayerQuad screen = MakeQuad(3440, 1440);
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    CHECK(g_received.size() == 1);
    CHECK(std::memcmp(g_received[0].data(), &screen, sizeof(screen)) == 0);

    std::printf("eye views: a mono frame locates them: each eye's asymmetric field of view and its pose\n");
    CHECK(getEyeViews(eyeFov, eyePose) == 1);
    CHECK(SameFov(eyeFov[0], kEyeFov[0]) && SameFov(eyeFov[1], kEyeFov[1]));
    CHECK(Near(eyePose[0].position.x, -0.032f) && Near(eyePose[1].position.x, 0.032f) && Near(eyePose[1].position.z, 0.0f));
    CHECK(Near(eyePose[0].orientation.w, 1.0f) && Near(eyePose[1].orientation.y, 0.0f));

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
    std::printf("quad mode: automatic IPD keeps the last eye distance while tracking is lost\n");
    g_viewsValid = false;
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    if (g_received.size() == 2) CHECK(Near(ReceivedQuad(1).pose.position.x, 0.034f));
    std::printf("quad mode: automatic IPD falls back to the configured value before any eye views this session\n");
    CHECK(destroySession(kSession) == XR_SUCCESS);  // empties the eye views
    CHECK(getEyeViews(eyeFov, eyePose) == 0);
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    if (g_received.size() == 2) CHECK(Near(ReceivedQuad(1).pose.position.x, 0.0315f));
    CHECK(getEyeViews(eyeFov, eyePose) == 0);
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

    std::printf("projection mode: keeps working while tracking is lost\n");
    g_viewsValid = false;
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    CHECK(g_receivedTypes.size() == 1 && g_receivedTypes[0] == XR_TYPE_COMPOSITION_LAYER_PROJECTION);
    std::printf("projection mode: falls back to quads without eye views this session\n");
    CHECK(destroySession(kSession) == XR_SUCCESS);
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    CHECK(g_receivedTypes.size() == 2 && g_receivedTypes[0] == XR_TYPE_COMPOSITION_LAYER_QUAD);
    g_viewsValid = true;
    renderEvent(kMono);

    TestWideFrames(layer);
    TestScreenClamp(layer);
    TestRecommendedEyeSize(layer, getRecommended);
    TestImmersive(layer, getCounters);
    TestImmersiveEyeSwapchains(layer);
    TestEyeSwapchains(layer);
    TestCurvedScreen(layer, setScreenCurve);
    TestWaitFrame(waitFrame, getStats);
    TestRenderTiming(renderEventAndData, getStats, endFrame, screen);
    TestBlockedTime(getStats, endFrame, waitImage, screen);
    TestStatsSize(getStats);
    TestGpuTimerRing();
    TestD3D11Queries();
    TestFrameBreakdown(layer, getFrameSegments);
    TestCylinderFallback(request, layer, setScreenCurve, hasCylinderLayers);  // re-creates the instance
    TestRefreshRateFallback(request, layer, waitFrame);  // last: it re-creates the instance without the extension

    char status[256];
    getStatus(status, sizeof(status));
    std::printf("status: %s\n", status);
    g_context->Release();
    g_device->Release();

    std::printf(g_failures == 0 ? "ALL TESTS PASSED\n" : "%d CHECK(S) FAILED\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
