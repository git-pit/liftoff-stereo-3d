// Minimal OpenXR 1.0 declarations used by the Liftoff Stereo 3D API layer.
// Only the types this layer touches are declared. Layouts follow the OpenXR 1.0
// specification (openxr.h and loader_interfaces.h) for 64-bit Windows.
#pragma once

#include <cstddef>
#include <cstdint>

#define XRAPI_CALL __stdcall
#define XRAPI_PTR XRAPI_CALL

typedef int32_t XrResult;
typedef uint64_t XrVersion;
typedef int64_t XrTime;
typedef int64_t XrDuration;
typedef uint32_t XrBool32;
typedef uint64_t XrFlags64;
typedef uint64_t XrSystemId;
typedef XrFlags64 XrCompositionLayerFlags;
typedef XrFlags64 XrViewStateFlags;
typedef XrFlags64 XrSessionCreateFlags;
typedef XrFlags64 XrSwapchainCreateFlags;
typedef XrFlags64 XrSwapchainUsageFlags;

// Direct3D 11 objects are only passed around as pointers here (XR_KHR_D3D11_enable).
struct ID3D11Device;
struct ID3D11Texture2D;

typedef struct XrInstance_T* XrInstance;
typedef struct XrSession_T* XrSession;
typedef struct XrSpace_T* XrSpace;
typedef struct XrSwapchain_T* XrSwapchain;

#define XR_NULL_HANDLE nullptr
#define XR_INFINITE_DURATION 0x7fffffffffffffffLL

#define XR_SUCCESS 0
#define XR_ERROR_VALIDATION_FAILURE (-1)
#define XR_ERROR_RUNTIME_FAILURE (-2)
#define XR_ERROR_INITIALIZATION_FAILED (-6)
#define XR_ERROR_FUNCTION_UNSUPPORTED (-7)
#define XR_ERROR_EXTENSION_NOT_PRESENT (-9)
#define XR_FAILED(r) ((r) < 0)

#define XR_MAKE_VERSION(major, minor, patch) \
    ((((uint64_t)(major) & 0xffffULL) << 48) | (((uint64_t)(minor) & 0xffffULL) << 32) | ((uint64_t)(patch) & 0xffffffffULL))

#define XR_MAX_API_LAYER_NAME_SIZE 256

typedef enum XrStructureType {
    XR_TYPE_UNKNOWN = 0,
    XR_TYPE_INSTANCE_CREATE_INFO = 3,
    XR_TYPE_VIEW_LOCATE_INFO = 6,
    XR_TYPE_VIEW = 7,
    XR_TYPE_SESSION_CREATE_INFO = 8,
    XR_TYPE_SWAPCHAIN_CREATE_INFO = 9,
    XR_TYPE_VIEW_STATE = 11,
    XR_TYPE_FRAME_END_INFO = 12,
    XR_TYPE_FRAME_WAIT_INFO = 33,
    XR_TYPE_COMPOSITION_LAYER_PROJECTION = 35,
    XR_TYPE_COMPOSITION_LAYER_QUAD = 36,
    XR_TYPE_VIEW_CONFIGURATION_VIEW = 41,
    XR_TYPE_FRAME_STATE = 44,
    XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW = 48,
    XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO = 55,
    XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO = 56,
    XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO = 57,
    XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR = 1000017000,
    XR_TYPE_GRAPHICS_BINDING_D3D11_KHR = 1000027000,
    XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR = 1000027001,
    XR_STRUCTURE_TYPE_MAX_ENUM = 0x7FFFFFFF
} XrStructureType;

typedef enum XrEyeVisibility {
    XR_EYE_VISIBILITY_BOTH = 0,
    XR_EYE_VISIBILITY_LEFT = 1,
    XR_EYE_VISIBILITY_RIGHT = 2,
    XR_EYE_VISIBILITY_MAX_ENUM = 0x7FFFFFFF
} XrEyeVisibility;

typedef enum XrViewConfigurationType {
    XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO = 2,
    XR_VIEW_CONFIGURATION_TYPE_MAX_ENUM = 0x7FFFFFFF
} XrViewConfigurationType;

typedef enum XrEnvironmentBlendMode {
    XR_ENVIRONMENT_BLEND_MODE_OPAQUE = 1,
    XR_ENVIRONMENT_BLEND_MODE_MAX_ENUM = 0x7FFFFFFF
} XrEnvironmentBlendMode;

#define XR_VIEW_STATE_ORIENTATION_VALID_BIT 0x00000001ULL
#define XR_VIEW_STATE_POSITION_VALID_BIT 0x00000002ULL
#define XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT 0x00000001ULL
#define XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT 0x00000010ULL

typedef struct XrBaseInStructure {
    XrStructureType type;
    const struct XrBaseInStructure* next;
} XrBaseInStructure;

typedef struct XrVector3f { float x, y, z; } XrVector3f;
typedef struct XrQuaternionf { float x, y, z, w; } XrQuaternionf;
typedef struct XrPosef { XrQuaternionf orientation; XrVector3f position; } XrPosef;
typedef struct XrOffset2Di { int32_t x, y; } XrOffset2Di;
typedef struct XrExtent2Di { int32_t width, height; } XrExtent2Di;
typedef struct XrRect2Di { XrOffset2Di offset; XrExtent2Di extent; } XrRect2Di;
typedef struct XrExtent2Df { float width, height; } XrExtent2Df;
typedef struct XrFovf { float angleLeft, angleRight, angleUp, angleDown; } XrFovf;

typedef struct XrSwapchainSubImage {
    XrSwapchain swapchain;
    XrRect2Di imageRect;
    uint32_t imageArrayIndex;
} XrSwapchainSubImage;

typedef struct XrCompositionLayerBaseHeader {
    XrStructureType type;
    const void* next;
    XrCompositionLayerFlags layerFlags;
    XrSpace space;
} XrCompositionLayerBaseHeader;

typedef struct XrCompositionLayerQuad {
    XrStructureType type;
    const void* next;
    XrCompositionLayerFlags layerFlags;
    XrSpace space;
    XrEyeVisibility eyeVisibility;
    XrSwapchainSubImage subImage;
    XrPosef pose;
    XrExtent2Df size;
} XrCompositionLayerQuad;

typedef struct XrCompositionLayerProjectionView {
    XrStructureType type;
    const void* next;
    XrPosef pose;
    XrFovf fov;
    XrSwapchainSubImage subImage;
} XrCompositionLayerProjectionView;

typedef struct XrCompositionLayerProjection {
    XrStructureType type;
    const void* next;
    XrCompositionLayerFlags layerFlags;
    XrSpace space;
    uint32_t viewCount;
    const XrCompositionLayerProjectionView* views;
} XrCompositionLayerProjection;

// XR_KHR_composition_layer_cylinder: the image on the inside of a section of a vertical cylinder.
// pose is the cylinder's centre (on its axis, which is the pose's y axis); the visible section is
// centred on the pose's -z direction, centralAngle wide (radians), and its height is
// radius * centralAngle / aspectRatio.
typedef struct XrCompositionLayerCylinderKHR {
    XrStructureType type;
    const void* next;
    XrCompositionLayerFlags layerFlags;
    XrSpace space;
    XrEyeVisibility eyeVisibility;
    XrSwapchainSubImage subImage;
    XrPosef pose;
    float radius;
    float centralAngle;
    float aspectRatio;
} XrCompositionLayerCylinderKHR;

typedef struct XrFrameEndInfo {
    XrStructureType type;
    const void* next;
    XrTime displayTime;
    XrEnvironmentBlendMode environmentBlendMode;
    uint32_t layerCount;
    const XrCompositionLayerBaseHeader* const* layers;
} XrFrameEndInfo;

typedef struct XrViewLocateInfo {
    XrStructureType type;
    const void* next;
    XrViewConfigurationType viewConfigurationType;
    XrTime displayTime;
    XrSpace space;
} XrViewLocateInfo;

typedef struct XrViewState {
    XrStructureType type;
    void* next;
    XrViewStateFlags viewStateFlags;
} XrViewState;

typedef struct XrView {
    XrStructureType type;
    void* next;
    XrPosef pose;
    XrFovf fov;
} XrView;

typedef struct XrViewConfigurationView {
    XrStructureType type;
    void* next;
    uint32_t recommendedImageRectWidth;
    uint32_t maxImageRectWidth;
    uint32_t recommendedImageRectHeight;
    uint32_t maxImageRectHeight;
    uint32_t recommendedSwapchainSampleCount;
    uint32_t maxSwapchainSampleCount;
} XrViewConfigurationView;

typedef struct XrFrameWaitInfo {
    XrStructureType type;
    const void* next;
} XrFrameWaitInfo;

typedef struct XrFrameState {
    XrStructureType type;
    void* next;
    XrTime predictedDisplayTime;
    XrDuration predictedDisplayPeriod;
    XrBool32 shouldRender;
} XrFrameState;

typedef struct XrSwapchainImageWaitInfo {
    XrStructureType type;
    const void* next;
    XrDuration timeout;
} XrSwapchainImageWaitInfo;

typedef struct XrSessionCreateInfo {
    XrStructureType type;
    const void* next;
    XrSessionCreateFlags createFlags;
    XrSystemId systemId;
} XrSessionCreateInfo;

typedef struct XrGraphicsBindingD3D11KHR {
    XrStructureType type;
    const void* next;
    ID3D11Device* device;
} XrGraphicsBindingD3D11KHR;

// The Direct3D 11 device in a session's graphics binding (XrSessionCreateInfo::next), or nullptr.
inline ID3D11Device* D3D11DeviceIn(const void* next) {
    const XrBaseInStructure* s = static_cast<const XrBaseInStructure*>(next);
    while (s && s->type != XR_TYPE_GRAPHICS_BINDING_D3D11_KHR) s = s->next;
    return s ? reinterpret_cast<const XrGraphicsBindingD3D11KHR*>(s)->device : nullptr;
}

typedef struct XrSwapchainCreateInfo {
    XrStructureType type;
    const void* next;
    XrSwapchainCreateFlags createFlags;
    XrSwapchainUsageFlags usageFlags;
    int64_t format;
    uint32_t sampleCount;
    uint32_t width;
    uint32_t height;
    uint32_t faceCount;
    uint32_t arraySize;
    uint32_t mipCount;
} XrSwapchainCreateInfo;

typedef struct XrSwapchainImageBaseHeader {
    XrStructureType type;
    void* next;
} XrSwapchainImageBaseHeader;

typedef struct XrSwapchainImageD3D11KHR {
    XrStructureType type;
    void* next;
    ID3D11Texture2D* texture;
} XrSwapchainImageD3D11KHR;

typedef struct XrSwapchainImageAcquireInfo {
    XrStructureType type;
    const void* next;
} XrSwapchainImageAcquireInfo;

typedef struct XrSwapchainImageReleaseInfo {
    XrStructureType type;
    const void* next;
} XrSwapchainImageReleaseInfo;

typedef struct XrApplicationInfo {
    char applicationName[128];
    uint32_t applicationVersion;
    char engineName[128];
    uint32_t engineVersion;
    XrVersion apiVersion;
} XrApplicationInfo;

typedef struct XrInstanceCreateInfo {
    XrStructureType type;
    const void* next;
    XrFlags64 createFlags;
    XrApplicationInfo applicationInfo;
    uint32_t enabledApiLayerCount;
    const char* const* enabledApiLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* enabledExtensionNames;
} XrInstanceCreateInfo;

typedef void(XRAPI_PTR* PFN_xrVoidFunction)(void);
typedef XrResult(XRAPI_PTR* PFN_xrGetInstanceProcAddr)(XrInstance instance, const char* name, PFN_xrVoidFunction* function);
typedef XrResult(XRAPI_PTR* PFN_xrEndFrame)(XrSession session, const XrFrameEndInfo* frameEndInfo);
typedef XrResult(XRAPI_PTR* PFN_xrWaitFrame)(XrSession session, const XrFrameWaitInfo* frameWaitInfo,
                                             XrFrameState* frameState);
typedef XrResult(XRAPI_PTR* PFN_xrWaitSwapchainImage)(XrSwapchain swapchain, const XrSwapchainImageWaitInfo* waitInfo);
typedef XrResult(XRAPI_PTR* PFN_xrLocateViews)(XrSession session, const XrViewLocateInfo* viewLocateInfo,
                                               XrViewState* viewState, uint32_t viewCapacityInput,
                                               uint32_t* viewCountOutput, XrView* views);
typedef XrResult(XRAPI_PTR* PFN_xrEnumerateViewConfigurationViews)(XrInstance instance, XrSystemId systemId,
                                                                   XrViewConfigurationType viewConfigurationType,
                                                                   uint32_t viewCapacityInput, uint32_t* viewCountOutput,
                                                                   XrViewConfigurationView* views);
typedef XrResult(XRAPI_PTR* PFN_xrCreateSession)(XrInstance instance, const XrSessionCreateInfo* createInfo,
                                                 XrSession* session);
typedef XrResult(XRAPI_PTR* PFN_xrDestroySession)(XrSession session);
typedef XrResult(XRAPI_PTR* PFN_xrCreateSwapchain)(XrSession session, const XrSwapchainCreateInfo* createInfo,
                                                   XrSwapchain* swapchain);
typedef XrResult(XRAPI_PTR* PFN_xrDestroySwapchain)(XrSwapchain swapchain);
typedef XrResult(XRAPI_PTR* PFN_xrEnumerateSwapchainImages)(XrSwapchain swapchain, uint32_t imageCapacityInput,
                                                            uint32_t* imageCountOutput,
                                                            XrSwapchainImageBaseHeader* images);
typedef XrResult(XRAPI_PTR* PFN_xrAcquireSwapchainImage)(XrSwapchain swapchain,
                                                         const XrSwapchainImageAcquireInfo* acquireInfo,
                                                         uint32_t* index);
typedef XrResult(XRAPI_PTR* PFN_xrReleaseSwapchainImage)(XrSwapchain swapchain,
                                                         const XrSwapchainImageReleaseInfo* releaseInfo);
// XR_FB_display_refresh_rate
typedef XrResult(XRAPI_PTR* PFN_xrGetDisplayRefreshRateFB)(XrSession session, float* displayRefreshRate);

// ---- loader_interfaces.h ----

typedef enum XrLoaderInterfaceStructs {
    XR_LOADER_INTERFACE_STRUCT_UNINTIALIZED = 0,
    XR_LOADER_INTERFACE_STRUCT_LOADER_INFO,
    XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST,
    XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST,
    XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO,
    XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO,
} XrLoaderInterfaceStructs;

#define XR_LOADER_INFO_STRUCT_VERSION 1
#define XR_API_LAYER_INFO_STRUCT_VERSION 1
#define XR_API_LAYER_CREATE_INFO_STRUCT_VERSION 1
#define XR_API_LAYER_NEXT_INFO_STRUCT_VERSION 1
#define XR_CURRENT_LOADER_API_LAYER_VERSION 1
#define XR_API_LAYER_MAX_SETTINGS_PATH_SIZE 512

typedef struct XrNegotiateLoaderInfo {
    XrLoaderInterfaceStructs structType;
    uint32_t structVersion;
    size_t structSize;
    uint32_t minInterfaceVersion;
    uint32_t maxInterfaceVersion;
    XrVersion minApiVersion;
    XrVersion maxApiVersion;
} XrNegotiateLoaderInfo;

struct XrApiLayerCreateInfo;
typedef XrResult(XRAPI_PTR* PFN_xrCreateApiLayerInstance)(const XrInstanceCreateInfo* info,
                                                          const struct XrApiLayerCreateInfo* apiLayerInfo,
                                                          XrInstance* instance);

typedef struct XrNegotiateApiLayerRequest {
    XrLoaderInterfaceStructs structType;
    uint32_t structVersion;
    size_t structSize;
    uint32_t layerInterfaceVersion;
    XrVersion layerApiVersion;
    PFN_xrGetInstanceProcAddr getInstanceProcAddr;
    PFN_xrCreateApiLayerInstance createApiLayerInstance;
} XrNegotiateApiLayerRequest;

typedef struct XrApiLayerNextInfo {
    XrLoaderInterfaceStructs structType;
    uint32_t structVersion;
    size_t structSize;
    char layerName[XR_MAX_API_LAYER_NAME_SIZE];
    PFN_xrGetInstanceProcAddr nextGetInstanceProcAddr;
    PFN_xrCreateApiLayerInstance nextCreateApiLayerInstance;
    struct XrApiLayerNextInfo* next;
} XrApiLayerNextInfo;

typedef struct XrApiLayerCreateInfo {
    XrLoaderInterfaceStructs structType;
    uint32_t structVersion;
    size_t structSize;
    void* loaderInstance;
    char settings_file_location[XR_API_LAYER_MAX_SETTINGS_PATH_SIZE];
    XrApiLayerNextInfo* nextInfo;
} XrApiLayerCreateInfo;

static_assert(sizeof(XrCompositionLayerQuad) == 112, "XrCompositionLayerQuad layout");
static_assert(offsetof(XrCompositionLayerQuad, subImage) == 40, "XrCompositionLayerQuad layout");
static_assert(sizeof(XrCompositionLayerCylinderKHR) == 112, "XrCompositionLayerCylinderKHR layout");
static_assert(offsetof(XrCompositionLayerCylinderKHR, radius) == 100, "XrCompositionLayerCylinderKHR layout");
static_assert(sizeof(XrCompositionLayerProjectionView) == 96, "XrCompositionLayerProjectionView layout");
static_assert(sizeof(XrFrameEndInfo) == 40, "XrFrameEndInfo layout");
static_assert(sizeof(XrView) == 64, "XrView layout");
static_assert(sizeof(XrFrameWaitInfo) == 16, "XrFrameWaitInfo layout");
static_assert(sizeof(XrFrameState) == 40, "XrFrameState layout");
static_assert(offsetof(XrFrameState, predictedDisplayPeriod) == 24, "XrFrameState layout");
static_assert(sizeof(XrSwapchainImageWaitInfo) == 24, "XrSwapchainImageWaitInfo layout");
static_assert(sizeof(XrSessionCreateInfo) == 32, "XrSessionCreateInfo layout");
static_assert(sizeof(XrGraphicsBindingD3D11KHR) == 24, "XrGraphicsBindingD3D11KHR layout");
static_assert(sizeof(XrSwapchainCreateInfo) == 64, "XrSwapchainCreateInfo layout");
static_assert(offsetof(XrSwapchainCreateInfo, format) == 32, "XrSwapchainCreateInfo layout");
static_assert(sizeof(XrSwapchainImageD3D11KHR) == 24, "XrSwapchainImageD3D11KHR layout");
static_assert(offsetof(XrApiLayerCreateInfo, nextInfo) == 536, "XrApiLayerCreateInfo layout");
static_assert(sizeof(XrApplicationInfo) == 272, "XrApplicationInfo layout");
static_assert(offsetof(XrInstanceCreateInfo, enabledExtensionNames) == 320, "XrInstanceCreateInfo layout");
static_assert(sizeof(XrInstanceCreateInfo) == 328, "XrInstanceCreateInfo layout");
