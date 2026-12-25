// SPDX-License-Identifier: GPL-3.0-or-later
//
// Runtime-loaded OpenXR probe, Vulkan quad swapchain helpers, head pose, and
// XR_EXT_hand_tracking bridge for Meta Quest (Horizon OS).
// Deliberately avoids compile-time openxr.h / vulkan.h / libopenxr_loader.so
// dependencies so standard Android/phone builds and CI succeed unchanged.

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <jni.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "iDroidXR", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "iDroidXR", __VA_ARGS__)

/* ---- Minimal ABI-accurate OpenXR 1.0 + Extension types ---- */

typedef int32_t XrResult;
typedef uint32_t XrBool32;
typedef uint64_t XrInstance;
typedef uint64_t XrSession;
typedef uint64_t XrSpace;
typedef uint64_t XrSwapchain;
typedef uint64_t XrHandTrackerEXT;
typedef uint64_t XrSystemId;
typedef uint32_t XrStructureType;
typedef uint64_t XrVersion;
typedef uint64_t XrFlags64;
typedef int64_t XrTime;
typedef int64_t XrDuration;
typedef uint32_t XrFormFactor;
typedef uint32_t XrReferenceSpaceType;
typedef uint32_t XrViewConfigurationType;
typedef uint32_t XrHandEXT;
typedef uint32_t XrHandJointSetEXT;

typedef void (*PFN_xrVoidFunction)(void);

enum {
  XR_FALSE = 0,
  XR_TRUE = 1,
  XR_SUCCESS = 0,
  XR_NULL_HANDLE = 0,
  XR_NULL_SYSTEM_ID = 0,

  XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY = 1,
  XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO = 2,
  XR_REFERENCE_SPACE_TYPE_VIEW = 1,
  XR_REFERENCE_SPACE_TYPE_LOCAL = 2,
  XR_REFERENCE_SPACE_TYPE_STAGE = 3,

  XR_TYPE_INSTANCE_CREATE_INFO = 3,
  XR_TYPE_SYSTEM_GET_INFO = 4,
  XR_TYPE_SYSTEM_PROPERTIES = 5,
  XR_TYPE_SESSION_CREATE_INFO = 8,
  XR_TYPE_SWAPCHAIN_CREATE_INFO = 9,
  XR_TYPE_VIEW_LOCATE_INFO = 6,
  XR_TYPE_VIEW = 7,
  XR_TYPE_VIEW_STATE = 11,
  XR_TYPE_INSTANCE_PROPERTIES = 32,
  XR_TYPE_REFERENCE_SPACE_CREATE_INFO = 37,
  XR_TYPE_COMPOSITION_LAYER_QUAD = 36,
  XR_TYPE_SPACE_LOCATION = 42,
  XR_TYPE_EXTENSION_PROPERTIES = 2,
  XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO = 55,
  XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO = 56,
  XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO = 57,
  XR_TYPE_FRAME_WAIT_INFO = 33,
  XR_TYPE_FRAME_STATE = 44,
  XR_TYPE_FRAME_BEGIN_INFO = 46,
  XR_TYPE_FRAME_END_INFO = 12,
  XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR = 1000025000,
  XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR = 1000025002,
  XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR = 1000008000,
  XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR = 1000089000,

  /* XR_EXT_hand_tracking */
  XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT = 1000051000,
  XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT = 1000051001,
  XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT = 1000051002,
  XR_TYPE_HAND_JOINT_LOCATIONS_EXT = 1000051003,
  XR_HAND_LEFT_EXT = 1,
  XR_HAND_RIGHT_EXT = 2,
  XR_HAND_JOINT_SET_DEFAULT_EXT = 0,
  XR_HAND_JOINT_COUNT_EXT = 26,
  XR_HAND_JOINT_THUMB_TIP_EXT = 5,
  XR_HAND_JOINT_INDEX_TIP_EXT = 10,

  XR_SPACE_LOCATION_ORIENTATION_VALID_BIT = 0x00000001,
  XR_SPACE_LOCATION_POSITION_VALID_BIT = 0x00000002,
  XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT = 0x00000004,
  XR_SPACE_LOCATION_POSITION_TRACKED_BIT = 0x00000008,

  XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT = 0x00000001,
  XR_SWAPCHAIN_USAGE_SAMPLED_BIT = 0x00000020,
  XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT = 0x00000010,

  XR_ENVIRONMENT_BLEND_MODE_OPAQUE = 1,
  XR_EYE_VISIBILITY_BOTH = 0,

  XR_API_VERSION_1_0 = (1ULL << 48),
  XR_MAX_APPLICATION_NAME_SIZE = 128,
  XR_MAX_ENGINE_NAME_SIZE = 128,
  XR_MAX_RUNTIME_NAME_SIZE = 128,
  XR_MAX_SYSTEM_NAME_SIZE = 256,
  XR_MAX_EXTENSION_NAME_SIZE = 128,
};

typedef struct { float x, y, z, w; } XrQuaternionf;
typedef struct { float x, y, z; } XrVector3f;
typedef struct { float width, height; } XrExtent2Df;
typedef struct { int32_t x, y; } XrOffset2Di;
typedef struct { int32_t width, height; } XrExtent2Di;
typedef struct { XrOffset2Di offset; XrExtent2Di extent; } XrRect2Di;
typedef struct { XrQuaternionf orientation; XrVector3f position; } XrPosef;
typedef struct { float angleLeft, angleRight, angleUp, angleDown; } XrFovf;

typedef struct {
  XrStructureType type;
  const void* next;
  JavaVM* applicationVM;
  void* applicationContext;
} XrLoaderInitInfoAndroidKHR;

typedef struct {
  XrStructureType type;
  const void* next;
  JavaVM* applicationVM;
  jobject applicationActivity;
} XrInstanceCreateInfoAndroidKHR;

typedef struct {
  char applicationName[XR_MAX_APPLICATION_NAME_SIZE];
  uint32_t applicationVersion;
  char engineName[XR_MAX_ENGINE_NAME_SIZE];
  uint32_t engineVersion;
  XrVersion apiVersion;
} XrApplicationInfo;

typedef struct {
  XrStructureType type;
  const void* next;
  XrFlags64 createFlags;
  XrApplicationInfo applicationInfo;
  uint32_t enabledApiLayerCount;
  const char* const* enabledApiLayerNames;
  uint32_t enabledExtensionCount;
  const char* const* enabledExtensionNames;
} XrInstanceCreateInfo;

typedef struct {
  XrStructureType type;
  void* next;
  XrVersion runtimeVersion;
  char runtimeName[XR_MAX_RUNTIME_NAME_SIZE];
} XrInstanceProperties;

typedef struct {
  XrStructureType type;
  void* next;
  char extensionName[XR_MAX_EXTENSION_NAME_SIZE];
  uint32_t extensionVersion;
} XrExtensionProperties;

typedef struct {
  XrStructureType type;
  const void* next;
  XrFormFactor formFactor;
} XrSystemGetInfo;

typedef struct {
  uint32_t maxSwapchainImageHeight;
  uint32_t maxSwapchainImageWidth;
  uint32_t maxLayerCount;
} XrSystemGraphicsProperties;

typedef struct {
  XrBool32 orientationTracking;
  XrBool32 positionTracking;
} XrSystemTrackingProperties;

typedef struct {
  XrStructureType type;
  void* next;
  XrSystemId systemId;
  uint32_t vendorId;
  char systemName[XR_MAX_SYSTEM_NAME_SIZE];
  XrSystemGraphicsProperties graphicsProperties;
  XrSystemTrackingProperties trackingProperties;
} XrSystemProperties;

typedef struct {
  XrStructureType type;
  void* next;
  XrBool32 supportsHandTracking;
} XrSystemHandTrackingPropertiesEXT;

typedef struct {
  XrStructureType type;
  const void* next;
  void* instance;       /* VkInstance */
  void* physicalDevice; /* VkPhysicalDevice */
  void* device;         /* VkDevice */
  uint32_t queueFamilyIndex;
  uint32_t queueIndex;
} XrGraphicsBindingVulkanKHR;

typedef struct {
  XrStructureType type;
  void* next;
  XrVersion minApiVersionSupported;
  XrVersion maxApiVersionSupported;
} XrGraphicsRequirementsVulkanKHR;

typedef struct {
  XrStructureType type;
  const void* next;
  XrFlags64 createFlags;
  XrSystemId systemId;
} XrSessionCreateInfo;

typedef struct {
  XrStructureType type;
  const void* next;
  XrReferenceSpaceType referenceSpaceType;
  XrPosef poseInReferenceSpace;
} XrReferenceSpaceCreateInfo;

typedef struct {
  XrStructureType type;
  void* next;
  XrFlags64 locationFlags;
  XrPosef pose;
} XrSpaceLocation;

typedef struct {
  XrStructureType type;
  const void* next;
  XrViewConfigurationType viewConfigurationType;
  XrTime displayTime;
  XrSpace space;
} XrViewLocateInfo;

typedef struct {
  XrStructureType type;
  void* next;
  XrFlags64 viewStateFlags;
} XrViewState;

typedef struct {
  XrStructureType type;
  void* next;
  XrPosef pose;
  XrFovf fov;
} XrView;

typedef struct {
  XrStructureType type;
  const void* next;
  XrFlags64 createFlags;
  XrFlags64 usageFlags;
  int64_t format;
  uint32_t sampleCount;
  uint32_t width;
  uint32_t height;
  uint32_t faceCount;
  uint32_t arraySize;
  uint32_t mipCount;
} XrSwapchainCreateInfo;

typedef struct {
  XrSwapchain swapchain;
  XrRect2Di imageRect;
  uint32_t imageArrayIndex;
} XrSwapchainSubImage;

typedef struct {
  XrStructureType type;
  const void* next;
  XrFlags64 layerFlags;
  XrSpace space;
  uint32_t eyeVisibility;
  XrSwapchainSubImage subImage;
  XrPosef pose;
  XrExtent2Df size;
} XrCompositionLayerQuad;

typedef struct {
  XrStructureType type;
  const void* next;
} XrFrameWaitInfo;

typedef struct {
  XrStructureType type;
  void* next;
  XrTime predictedDisplayTime;
  XrDuration predictedDisplayPeriod;
  XrBool32 shouldRender;
} XrFrameState;

typedef struct {
  XrStructureType type;
  const void* next;
} XrFrameBeginInfo;

typedef struct {
  XrStructureType type;
  const void* next;
  XrTime displayTime;
  uint32_t environmentBlendMode;
  uint32_t layerCount;
  const void* const* layers;
} XrFrameEndInfo;

typedef struct {
  XrStructureType type;
  const void* next;
} XrSwapchainImageAcquireInfo;

typedef struct {
  XrStructureType type;
  const void* next;
  XrDuration timeout;
} XrSwapchainImageWaitInfo;

typedef struct {
  XrStructureType type;
  const void* next;
} XrSwapchainImageReleaseInfo;

typedef struct {
  XrStructureType type;
  const void* next;
  XrHandEXT hand;
  XrHandJointSetEXT handJointSet;
} XrHandTrackerCreateInfoEXT;

typedef struct {
  XrStructureType type;
  const void* next;
  XrSpace baseSpace;
  XrTime time;
} XrHandJointsLocateInfoEXT;

typedef struct {
  XrFlags64 locationFlags;
  XrPosef pose;
  float radius;
} XrHandJointLocationEXT;

typedef struct {
  XrStructureType type;
  void* next;
  XrBool32 isActive;
  uint32_t jointCount;
  XrHandJointLocationEXT* jointLocations;
} XrHandJointLocationsEXT;

/* Function pointers resolved dynamically from libopenxr_loader.so */
typedef XrResult (*PFN_xrGetInstanceProcAddr)(XrInstance, const char*, PFN_xrVoidFunction*);
typedef XrResult (*PFN_xrInitializeLoaderKHR)(const void*);
typedef XrResult (*PFN_xrEnumerateInstanceExtensionProperties)(const char*, uint32_t, uint32_t*,
                                                               XrExtensionProperties*);
typedef XrResult (*PFN_xrCreateInstance)(const void*, XrInstance*);
typedef XrResult (*PFN_xrDestroyInstance)(XrInstance);
typedef XrResult (*PFN_xrGetInstanceProperties)(XrInstance, void*);
typedef XrResult (*PFN_xrGetSystem)(XrInstance, const XrSystemGetInfo*, XrSystemId*);
typedef XrResult (*PFN_xrGetSystemProperties)(XrInstance, XrSystemId, XrSystemProperties*);
typedef XrResult (*PFN_xrGetVulkanGraphicsRequirementsKHR)(XrInstance, XrSystemId,
                                                           XrGraphicsRequirementsVulkanKHR*);
typedef XrResult (*PFN_xrCreateSession)(XrInstance, const XrSessionCreateInfo*, XrSession*);
typedef XrResult (*PFN_xrDestroySession)(XrSession);
typedef XrResult (*PFN_xrCreateReferenceSpace)(XrSession, const XrReferenceSpaceCreateInfo*,
                                               XrSpace*);
typedef XrResult (*PFN_xrDestroySpace)(XrSpace);
typedef XrResult (*PFN_xrLocateSpace)(XrSpace, XrSpace, XrTime, XrSpaceLocation*);
typedef XrResult (*PFN_xrLocateViews)(XrSession, const XrViewLocateInfo*, XrViewState*, uint32_t,
                                      uint32_t*, XrView*);
typedef XrResult (*PFN_xrCreateSwapchain)(XrSession, const XrSwapchainCreateInfo*, XrSwapchain*);
typedef XrResult (*PFN_xrDestroySwapchain)(XrSwapchain);
typedef XrResult (*PFN_xrAcquireSwapchainImage)(XrSwapchain, const XrSwapchainImageAcquireInfo*,
                                                uint32_t*);
typedef XrResult (*PFN_xrWaitSwapchainImage)(XrSwapchain, const XrSwapchainImageWaitInfo*);
typedef XrResult (*PFN_xrReleaseSwapchainImage)(XrSwapchain, const XrSwapchainImageReleaseInfo*);
typedef XrResult (*PFN_xrWaitFrame)(XrSession, const XrFrameWaitInfo*, XrFrameState*);
typedef XrResult (*PFN_xrBeginFrame)(XrSession, const XrFrameBeginInfo*);
typedef XrResult (*PFN_xrEndFrame)(XrSession, const XrFrameEndInfo*);
typedef XrResult (*PFN_xrCreateHandTrackerEXT)(XrSession, const XrHandTrackerCreateInfoEXT*,
                                               XrHandTrackerEXT*);
typedef XrResult (*PFN_xrDestroyHandTrackerEXT)(XrHandTrackerEXT);
typedef XrResult (*PFN_xrLocateHandJointsEXT)(XrHandTrackerEXT, const XrHandJointsLocateInfoEXT*,
                                              XrHandJointLocationsEXT*);

/* ---- Global state guarded by g_xr_lock ---- */

typedef struct {
  AHardwareBuffer* buffer;
  uint32_t width;
  uint32_t height;
  uint32_t stride;
  uint32_t format;
  int acquire_fence;
} StagedAhbFrame;

static pthread_mutex_t g_xr_lock = PTHREAD_MUTEX_INITIALIZER;
static void* g_loader = NULL;
static int g_loader_tried = 0;
static PFN_xrGetInstanceProcAddr g_get_proc = NULL;

static XrInstance g_instance = XR_NULL_HANDLE;
static XrSystemId g_system_id = XR_NULL_SYSTEM_ID;
static XrSession g_session = XR_NULL_HANDLE;
static XrSpace g_view_space = XR_NULL_HANDLE;
static XrSpace g_local_space = XR_NULL_HANDLE;
static XrSwapchain g_quad_swapchain = XR_NULL_HANDLE;
static uint32_t g_quad_width = 0;
static uint32_t g_quad_height = 0;
static XrTime g_last_predicted_time = 0;
static int g_session_active = 0;
/* Keep OpenXR probe-only until a real xrWaitFrame/xrBeginFrame/xrEndFrame loop exists. */
static int g_enable_xr_session = 0;

static int g_has_vulkan_enable = 0;
static int g_has_vulkan_enable2 = 0;
static int g_hand_tracking_supported = 0;
static XrHandTrackerEXT g_hand_trackers[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};

static StagedAhbFrame g_staged = {NULL, 0, 0, 0, 0, -1};

/* Cached instance-level function pointers */
static PFN_xrGetVulkanGraphicsRequirementsKHR g_fn_vk_reqs = NULL;
static PFN_xrCreateSession g_fn_create_session = NULL;
static PFN_xrDestroySession g_fn_destroy_session = NULL;
static PFN_xrCreateReferenceSpace g_fn_create_ref_space = NULL;
static PFN_xrDestroySpace g_fn_destroy_space = NULL;
static PFN_xrLocateSpace g_fn_locate_space = NULL;
static PFN_xrLocateViews g_fn_locate_views = NULL;
static PFN_xrCreateSwapchain g_fn_create_swapchain = NULL;
static PFN_xrDestroySwapchain g_fn_destroy_swapchain = NULL;
static PFN_xrAcquireSwapchainImage g_fn_acquire_image = NULL;
static PFN_xrWaitSwapchainImage g_fn_wait_image = NULL;
static PFN_xrReleaseSwapchainImage g_fn_release_image = NULL;
static PFN_xrWaitFrame g_fn_wait_frame = NULL;
static PFN_xrBeginFrame g_fn_begin_frame = NULL;
static PFN_xrEndFrame g_fn_end_frame = NULL;
static PFN_xrCreateHandTrackerEXT g_fn_create_hand = NULL;
static PFN_xrDestroyHandTrackerEXT g_fn_destroy_hand = NULL;
static PFN_xrLocateHandJointsEXT g_fn_locate_hands = NULL;

static PFN_xrVoidFunction resolve_locked(const char* name) {
  if (!g_get_proc || g_instance == XR_NULL_HANDLE) return NULL;
  PFN_xrVoidFunction fn = NULL;
  if (g_get_proc(g_instance, name, &fn) != XR_SUCCESS) return NULL;
  return fn;
}

static int ensure_loader_locked(void) {
  if (g_loader_tried) return g_get_proc != NULL;
  g_loader_tried = 1;
  g_loader = dlopen("libopenxr_loader.so", RTLD_NOW | RTLD_LOCAL);
  if (!g_loader) {
    LOGI("libopenxr_loader.so not present: %s", dlerror());
    return 0;
  }
  g_get_proc = (PFN_xrGetInstanceProcAddr)dlsym(g_loader, "xrGetInstanceProcAddr");
  if (!g_get_proc) {
    LOGW("xrGetInstanceProcAddr missing in libopenxr_loader.so");
    dlclose(g_loader);
    g_loader = NULL;
    return 0;
  }
  return 1;
}

static void clear_staged_frame_locked(void) {
  if (g_staged.buffer != NULL) {
    AHardwareBuffer_release(g_staged.buffer);
    g_staged.buffer = NULL;
  }
  if (g_staged.acquire_fence >= 0) {
    close(g_staged.acquire_fence);
    g_staged.acquire_fence = -1;
  }
  g_staged.width = 0;
  g_staged.height = 0;
  g_staged.stride = 0;
  g_staged.format = 0;
}

static void destroy_session_locked(void) {
  for (int i = 0; i < 2; ++i) {
    if (g_hand_trackers[i] != XR_NULL_HANDLE && g_fn_destroy_hand != NULL) {
      g_fn_destroy_hand(g_hand_trackers[i]);
    }
    g_hand_trackers[i] = XR_NULL_HANDLE;
  }
  if (g_quad_swapchain != XR_NULL_HANDLE && g_fn_destroy_swapchain != NULL) {
    g_fn_destroy_swapchain(g_quad_swapchain);
  }
  g_quad_swapchain = XR_NULL_HANDLE;
  g_quad_width = 0;
  g_quad_height = 0;
  if (g_view_space != XR_NULL_HANDLE && g_fn_destroy_space != NULL) {
    g_fn_destroy_space(g_view_space);
  }
  g_view_space = XR_NULL_HANDLE;
  if (g_local_space != XR_NULL_HANDLE && g_fn_destroy_space != NULL) {
    g_fn_destroy_space(g_local_space);
  }
  g_local_space = XR_NULL_HANDLE;
  if (g_session != XR_NULL_HANDLE && g_fn_destroy_session != NULL) {
    g_fn_destroy_session(g_session);
  }
  g_session = XR_NULL_HANDLE;
  g_last_predicted_time = 0;
}

static void clear_fn_ptrs_locked(void) {
  g_fn_vk_reqs = NULL;
  g_fn_create_session = NULL;
  g_fn_destroy_session = NULL;
  g_fn_create_ref_space = NULL;
  g_fn_destroy_space = NULL;
  g_fn_locate_space = NULL;
  g_fn_locate_views = NULL;
  g_fn_create_swapchain = NULL;
  g_fn_destroy_swapchain = NULL;
  g_fn_acquire_image = NULL;
  g_fn_wait_image = NULL;
  g_fn_release_image = NULL;
  g_fn_wait_frame = NULL;
  g_fn_begin_frame = NULL;
  g_fn_end_frame = NULL;
  g_fn_create_hand = NULL;
  g_fn_destroy_hand = NULL;
  g_fn_locate_hands = NULL;
}

static void destroy_instance_locked(void) {
  destroy_session_locked();
  clear_staged_frame_locked();
  if (g_instance != XR_NULL_HANDLE && g_get_proc != NULL) {
    PFN_xrVoidFunction raw = NULL;
    if (g_get_proc(g_instance, "xrDestroyInstance", &raw) == XR_SUCCESS && raw != NULL) {
      ((PFN_xrDestroyInstance)raw)(g_instance);
    }
  }
  g_instance = XR_NULL_HANDLE;
  g_system_id = XR_NULL_SYSTEM_ID;
  g_has_vulkan_enable = 0;
  g_has_vulkan_enable2 = 0;
  g_hand_tracking_supported = 0;
  g_session_active = 0;
  clear_fn_ptrs_locked();
}

static void resolve_instance_fns_locked(void) {
  g_fn_vk_reqs = (PFN_xrGetVulkanGraphicsRequirementsKHR)resolve_locked("xrGetVulkanGraphicsRequirementsKHR");
  g_fn_create_session = (PFN_xrCreateSession)resolve_locked("xrCreateSession");
  g_fn_destroy_session = (PFN_xrDestroySession)resolve_locked("xrDestroySession");
  g_fn_create_ref_space = (PFN_xrCreateReferenceSpace)resolve_locked("xrCreateReferenceSpace");
  g_fn_destroy_space = (PFN_xrDestroySpace)resolve_locked("xrDestroySpace");
  g_fn_locate_space = (PFN_xrLocateSpace)resolve_locked("xrLocateSpace");
  g_fn_locate_views = (PFN_xrLocateViews)resolve_locked("xrLocateViews");
  g_fn_create_swapchain = (PFN_xrCreateSwapchain)resolve_locked("xrCreateSwapchain");
  g_fn_destroy_swapchain = (PFN_xrDestroySwapchain)resolve_locked("xrDestroySwapchain");
  g_fn_acquire_image = (PFN_xrAcquireSwapchainImage)resolve_locked("xrAcquireSwapchainImage");
  g_fn_wait_image = (PFN_xrWaitSwapchainImage)resolve_locked("xrWaitSwapchainImage");
  g_fn_release_image = (PFN_xrReleaseSwapchainImage)resolve_locked("xrReleaseSwapchainImage");
  g_fn_wait_frame = (PFN_xrWaitFrame)resolve_locked("xrWaitFrame");
  g_fn_begin_frame = (PFN_xrBeginFrame)resolve_locked("xrBeginFrame");
  g_fn_end_frame = (PFN_xrEndFrame)resolve_locked("xrEndFrame");
  if (g_hand_tracking_supported) {
    g_fn_create_hand = (PFN_xrCreateHandTrackerEXT)resolve_locked("xrCreateHandTrackerEXT");
    g_fn_destroy_hand = (PFN_xrDestroyHandTrackerEXT)resolve_locked("xrDestroyHandTrackerEXT");
    g_fn_locate_hands = (PFN_xrLocateHandJointsEXT)resolve_locked("xrLocateHandJointsEXT");
  }
}

static void probe_extensions_locked(int* out_vk, int* out_vk2, int* out_hand) {
  *out_vk = 0;
  *out_vk2 = 0;
  *out_hand = 0;
  PFN_xrVoidFunction raw = NULL;
  if (g_get_proc(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", &raw) != XR_SUCCESS ||
      raw == NULL) {
    return;
  }
  PFN_xrEnumerateInstanceExtensionProperties enum_ext =
      (PFN_xrEnumerateInstanceExtensionProperties)raw;
  uint32_t count = 0;
  if (enum_ext(NULL, 0, &count, NULL) != XR_SUCCESS || count == 0) return;
  XrExtensionProperties* list =
      (XrExtensionProperties*)calloc(count, sizeof(XrExtensionProperties));
  if (!list) return;
  for (uint32_t i = 0; i < count; ++i) list[i].type = XR_TYPE_EXTENSION_PROPERTIES;
  if (enum_ext(NULL, count, &count, list) == XR_SUCCESS) {
    for (uint32_t i = 0; i < count; ++i) {
      if (strcmp(list[i].extensionName, "XR_KHR_vulkan_enable") == 0) *out_vk = 1;
      else if (strcmp(list[i].extensionName, "XR_KHR_vulkan_enable2") == 0) *out_vk2 = 1;
      else if (strcmp(list[i].extensionName, "XR_EXT_hand_tracking") == 0) *out_hand = 1;
    }
  }
  free(list);
}

static void query_system_locked(void) {
  PFN_xrVoidFunction get_sys_raw = resolve_locked("xrGetSystem");
  if (!get_sys_raw) return;
  XrSystemGetInfo sgi;
  memset(&sgi, 0, sizeof(sgi));
  sgi.type = XR_TYPE_SYSTEM_GET_INFO;
  sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
  if (((PFN_xrGetSystem)get_sys_raw)(g_instance, &sgi, &g_system_id) != XR_SUCCESS) {
    g_system_id = XR_NULL_SYSTEM_ID;
    return;
  }

  PFN_xrVoidFunction props_raw = resolve_locked("xrGetSystemProperties");
  if (!props_raw) return;
  XrSystemHandTrackingPropertiesEXT hand_props;
  memset(&hand_props, 0, sizeof(hand_props));
  hand_props.type = XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT;

  XrSystemProperties sp;
  memset(&sp, 0, sizeof(sp));
  sp.type = XR_TYPE_SYSTEM_PROPERTIES;
  if (g_hand_tracking_supported) sp.next = &hand_props;

  if (((PFN_xrGetSystemProperties)props_raw)(g_instance, g_system_id, &sp) == XR_SUCCESS) {
    if (g_hand_tracking_supported && !hand_props.supportsHandTracking) {
      g_hand_tracking_supported = 0;
    }
    LOGI("OpenXR system %llu (%s): max %ux%u layers=%u hand_tracking=%d vk1=%d vk2=%d",
         (unsigned long long)g_system_id, sp.systemName,
         sp.graphicsProperties.maxSwapchainImageWidth,
         sp.graphicsProperties.maxSwapchainImageHeight,
         sp.graphicsProperties.maxLayerCount,
         g_hand_tracking_supported, g_has_vulkan_enable, g_has_vulkan_enable2);
  }
}

/* ---- Optional C helpers for display.c / future Vulkan XR compositor ---- */

void xr_store_frame(AHardwareBuffer* buffer, uint32_t width, uint32_t height, int acquire_fence) {
  pthread_mutex_lock(&g_xr_lock);
  clear_staged_frame_locked();
  if (buffer != NULL) {
    AHardwareBuffer_acquire(buffer);
    AHardwareBuffer_Desc desc;
    memset(&desc, 0, sizeof(desc));
    AHardwareBuffer_describe(buffer, &desc);
    g_staged.buffer = buffer;
    g_staged.width = width ? width : desc.width;
    g_staged.height = height ? height : desc.height;
    g_staged.stride = desc.stride;
    g_staged.format = desc.format;
    g_staged.acquire_fence = (acquire_fence >= 0) ? fcntl(acquire_fence, F_DUPFD_CLOEXEC, 0) : -1;
  }
  pthread_mutex_unlock(&g_xr_lock);
}

int xr_create_vulkan_session(void* vk_instance, void* vk_physical_device, void* vk_device,
                             uint32_t queue_family_index, uint32_t queue_index) {
  pthread_mutex_lock(&g_xr_lock);
  if (!g_enable_xr_session) {
    LOGI("xrCreateSession disabled (probe-only mode: no frame loop yet)");
    pthread_mutex_unlock(&g_xr_lock);
    return 0;
  }
  if (g_instance == XR_NULL_HANDLE || g_system_id == XR_NULL_SYSTEM_ID ||
      !g_has_vulkan_enable || !g_fn_create_session || !g_fn_create_ref_space) {
    pthread_mutex_unlock(&g_xr_lock);
    return 0;
  }
  if (g_session != XR_NULL_HANDLE) {
    pthread_mutex_unlock(&g_xr_lock);
    return 1;
  }

  if (g_fn_vk_reqs) {
    XrGraphicsRequirementsVulkanKHR reqs;
    memset(&reqs, 0, sizeof(reqs));
    reqs.type = XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR;
    XrResult rr = g_fn_vk_reqs(g_instance, g_system_id, &reqs);
    if (rr != XR_SUCCESS) {
      LOGW("xrGetVulkanGraphicsRequirementsKHR failed: %d", (int)rr);
      pthread_mutex_unlock(&g_xr_lock);
      return 0;
    }
  }

  XrGraphicsBindingVulkanKHR binding;
  memset(&binding, 0, sizeof(binding));
  binding.type = XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR;
  binding.instance = vk_instance;
  binding.physicalDevice = vk_physical_device;
  binding.device = vk_device;
  binding.queueFamilyIndex = queue_family_index;
  binding.queueIndex = queue_index;

  XrSessionCreateInfo sci;
  memset(&sci, 0, sizeof(sci));
  sci.type = XR_TYPE_SESSION_CREATE_INFO;
  sci.next = &binding;
  sci.systemId = g_system_id;

  XrResult r = g_fn_create_session(g_instance, &sci, &g_session);
  if (r != XR_SUCCESS || g_session == XR_NULL_HANDLE) {
    LOGW("xrCreateSession (Vulkan) failed: %d", (int)r);
    g_session = XR_NULL_HANDLE;
    pthread_mutex_unlock(&g_xr_lock);
    return 0;
  }

  XrReferenceSpaceCreateInfo rsci;
  memset(&rsci, 0, sizeof(rsci));
  rsci.type = XR_TYPE_REFERENCE_SPACE_CREATE_INFO;
  rsci.poseInReferenceSpace.orientation.w = 1.0f;

  rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
  if (g_fn_create_ref_space(g_session, &rsci, &g_view_space) != XR_SUCCESS) {
    g_view_space = XR_NULL_HANDLE;
  }
  rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
  if (g_fn_create_ref_space(g_session, &rsci, &g_local_space) != XR_SUCCESS) {
    g_local_space = XR_NULL_HANDLE;
  }

  if (g_hand_tracking_supported && g_fn_create_hand) {
    for (int i = 0; i < 2; ++i) {
      XrHandTrackerCreateInfoEXT hci;
      memset(&hci, 0, sizeof(hci));
      hci.type = XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT;
      hci.hand = (i == 0) ? XR_HAND_LEFT_EXT : XR_HAND_RIGHT_EXT;
      hci.handJointSet = XR_HAND_JOINT_SET_DEFAULT_EXT;
      if (g_fn_create_hand(g_session, &hci, &g_hand_trackers[i]) != XR_SUCCESS) {
        g_hand_trackers[i] = XR_NULL_HANDLE;
      }
    }
  }

  pthread_mutex_unlock(&g_xr_lock);
  return 1;
}

int xr_create_quad_swapchain(uint32_t width, uint32_t height, int64_t vk_format) {
  pthread_mutex_lock(&g_xr_lock);
  if (g_session == XR_NULL_HANDLE || !g_fn_create_swapchain || width == 0 || height == 0) {
    pthread_mutex_unlock(&g_xr_lock);
    return 0;
  }
  if (g_quad_swapchain != XR_NULL_HANDLE && g_quad_width == width && g_quad_height == height) {
    pthread_mutex_unlock(&g_xr_lock);
    return 1;
  }
  if (g_quad_swapchain != XR_NULL_HANDLE && g_fn_destroy_swapchain) {
    g_fn_destroy_swapchain(g_quad_swapchain);
    g_quad_swapchain = XR_NULL_HANDLE;
    g_quad_width = 0;
    g_quad_height = 0;
  }
  XrSwapchainCreateInfo sci;
  memset(&sci, 0, sizeof(sci));
  sci.type = XR_TYPE_SWAPCHAIN_CREATE_INFO;
  sci.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
                   XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
  sci.format = vk_format;
  sci.sampleCount = 1;
  sci.width = width;
  sci.height = height;
  sci.faceCount = 1;
  sci.arraySize = 1;
  sci.mipCount = 1;

  if (g_fn_create_swapchain(g_session, &sci, &g_quad_swapchain) != XR_SUCCESS) {
    LOGW("xrCreateSwapchain(%ux%u, fmt=%lld) failed", width, height, (long long)vk_format);
    g_quad_swapchain = XR_NULL_HANDLE;
    pthread_mutex_unlock(&g_xr_lock);
    return 0;
  }
  g_quad_width = width;
  g_quad_height = height;
  pthread_mutex_unlock(&g_xr_lock);
  return 1;
}

/* Builds a comfortable floating visionOS panel quad layer in LOCAL space. */
void xr_build_quad_layer(XrCompositionLayerQuad* out_layer, XrSpace space, XrSwapchain swapchain,
                         uint32_t width, uint32_t height, float width_m, float distance_m) {
  memset(out_layer, 0, sizeof(*out_layer));
  out_layer->type = XR_TYPE_COMPOSITION_LAYER_QUAD;
  out_layer->space = space;
  out_layer->eyeVisibility = XR_EYE_VISIBILITY_BOTH;
  out_layer->subImage.swapchain = swapchain;
  out_layer->subImage.imageRect.extent.width = (int32_t)width;
  out_layer->subImage.imageRect.extent.height = (int32_t)height;
  out_layer->pose.orientation.w = 1.0f;
  out_layer->pose.position.z = -distance_m;
  float aspect = (height > 0) ? ((float)width / (float)height) : 1.6f;
  out_layer->size.width = width_m;
  out_layer->size.height = width_m / aspect;
}

static int locate_head_pose_locked(XrTime when, float out[7]) {
  if (!g_fn_locate_space || g_view_space == XR_NULL_HANDLE || g_local_space == XR_NULL_HANDLE) {
    return 0;
  }
  XrSpaceLocation loc;
  memset(&loc, 0, sizeof(loc));
  loc.type = XR_TYPE_SPACE_LOCATION;
  if (g_fn_locate_space(g_view_space, g_local_space, when, &loc) != XR_SUCCESS) return 0;
  const XrFlags64 need = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
  if ((loc.locationFlags & need) != need) return 0;
  out[0] = loc.pose.position.x;
  out[1] = loc.pose.position.y;
  out[2] = loc.pose.position.z;
  out[3] = loc.pose.orientation.x;
  out[4] = loc.pose.orientation.y;
  out[5] = loc.pose.orientation.z;
  out[6] = loc.pose.orientation.w;
  return 1;
}

static int locate_hand_joints_locked(int hand_idx, XrTime when,
                                     XrHandJointLocationEXT joints[XR_HAND_JOINT_COUNT_EXT]) {
  if (hand_idx < 0 || hand_idx > 1) return 0;
  if (!g_hand_tracking_supported || !g_fn_locate_hands ||
      g_hand_trackers[hand_idx] == XR_NULL_HANDLE || g_local_space == XR_NULL_HANDLE) {
    return 0;
  }
  memset(joints, 0, sizeof(XrHandJointLocationEXT) * XR_HAND_JOINT_COUNT_EXT);
  XrHandJointsLocateInfoEXT info;
  memset(&info, 0, sizeof(info));
  info.type = XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT;
  info.baseSpace = g_local_space;
  info.time = when;

  XrHandJointLocationsEXT locs;
  memset(&locs, 0, sizeof(locs));
  locs.type = XR_TYPE_HAND_JOINT_LOCATIONS_EXT;
  locs.jointCount = XR_HAND_JOINT_COUNT_EXT;
  locs.jointLocations = joints;

  if (g_fn_locate_hands(g_hand_trackers[hand_idx], &info, &locs) != XR_SUCCESS) return 0;
  return locs.isActive ? 1 : 0;
}

static void compute_pinch(const XrHandJointLocationEXT joints[XR_HAND_JOINT_COUNT_EXT],
                          float* out_distance, float* out_strength) {
  const XrFlags64 pos_valid = XR_SPACE_LOCATION_POSITION_VALID_BIT;
  const XrHandJointLocationEXT* thumb = &joints[XR_HAND_JOINT_THUMB_TIP_EXT];
  const XrHandJointLocationEXT* index = &joints[XR_HAND_JOINT_INDEX_TIP_EXT];
  if ((thumb->locationFlags & pos_valid) == 0 || (index->locationFlags & pos_valid) == 0) {
    *out_distance = -1.0f;
    *out_strength = 0.0f;
    return;
  }
  float dx = thumb->pose.position.x - index->pose.position.x;
  float dy = thumb->pose.position.y - index->pose.position.y;
  float dz = thumb->pose.position.z - index->pose.position.z;
  float dist = sqrtf(dx * dx + dy * dy + dz * dz);
  /* Map 1.5 cm (full pinch) .. 8.0 cm (open) to 1.0 .. 0.0 */
  float s = 1.0f - (dist - 0.015f) / (0.080f - 0.015f);
  if (s < 0.0f) s = 0.0f;
  if (s > 1.0f) s = 1.0f;
  *out_distance = dist;
  *out_strength = s;
}

/* ---- JNI exports for XrBridge.java ---- */

JNIEXPORT jboolean JNICALL
Java_dev_idroid_panel_XrBridge_nativeIsAvailable(JNIEnv* env, jclass clazz) {
  (void)env;
  (void)clazz;
  pthread_mutex_lock(&g_xr_lock);
  int ok = ensure_loader_locked();
  pthread_mutex_unlock(&g_xr_lock);
  return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_dev_idroid_panel_XrBridge_nativeStartProbe(JNIEnv* env, jclass clazz, jobject activity) {
  (void)clazz;
  pthread_mutex_lock(&g_xr_lock);
  if (!ensure_loader_locked()) {
    pthread_mutex_unlock(&g_xr_lock);
    return JNI_FALSE;
  }
  if (g_instance != XR_NULL_HANDLE) {
    g_session_active = (g_session != XR_NULL_HANDLE);
    pthread_mutex_unlock(&g_xr_lock);
    return JNI_TRUE;
  }

  JavaVM* vm = NULL;
  if ((*env)->GetJavaVM(env, &vm) != JNI_OK || vm == NULL) {
    LOGW("GetJavaVM failed");
    pthread_mutex_unlock(&g_xr_lock);
    return JNI_FALSE;
  }

  PFN_xrVoidFunction init_raw = NULL;
  if (g_get_proc(XR_NULL_HANDLE, "xrInitializeLoaderKHR", &init_raw) == XR_SUCCESS && init_raw != NULL) {
    XrLoaderInitInfoAndroidKHR init_info;
    memset(&init_info, 0, sizeof(init_info));
    init_info.type = XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR;
    init_info.applicationVM = vm;
    init_info.applicationContext = activity;
    XrResult ir = ((PFN_xrInitializeLoaderKHR)init_raw)(&init_info);
    if (ir != XR_SUCCESS) {
      LOGW("xrInitializeLoaderKHR failed: %d", (int)ir);
      pthread_mutex_unlock(&g_xr_lock);
      return JNI_FALSE;
    }
  }

  int has_vk = 0, has_vk2 = 0, has_hand = 0;
  probe_extensions_locked(&has_vk, &has_vk2, &has_hand);

  PFN_xrVoidFunction create_raw = NULL;
  if (g_get_proc(XR_NULL_HANDLE, "xrCreateInstance", &create_raw) != XR_SUCCESS || create_raw == NULL) {
    LOGW("xrCreateInstance unavailable");
    pthread_mutex_unlock(&g_xr_lock);
    return JNI_FALSE;
  }

  const char* exts[4];
  uint32_t ext_count = 0;
  exts[ext_count++] = "XR_KHR_android_create_instance";
  if (has_vk) exts[ext_count++] = "XR_KHR_vulkan_enable";
  else if (has_vk2) exts[ext_count++] = "XR_KHR_vulkan_enable2";
  if (has_hand) exts[ext_count++] = "XR_EXT_hand_tracking";

  XrInstanceCreateInfoAndroidKHR android_ci;
  memset(&android_ci, 0, sizeof(android_ci));
  android_ci.type = XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR;
  android_ci.applicationVM = vm;
  android_ci.applicationActivity = activity;

  XrInstanceCreateInfo ci;
  memset(&ci, 0, sizeof(ci));
  ci.type = XR_TYPE_INSTANCE_CREATE_INFO;
  ci.next = &android_ci;
  strncpy(ci.applicationInfo.applicationName, "iDroidXR", XR_MAX_APPLICATION_NAME_SIZE - 1);
  ci.applicationInfo.applicationVersion = 1;
  strncpy(ci.applicationInfo.engineName, "iDroid", XR_MAX_ENGINE_NAME_SIZE - 1);
  ci.applicationInfo.engineVersion = 1;
  ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
  ci.enabledExtensionCount = ext_count;
  ci.enabledExtensionNames = exts;

  XrResult r = ((PFN_xrCreateInstance)create_raw)(&ci, &g_instance);
  if (r != XR_SUCCESS || g_instance == XR_NULL_HANDLE) {
    LOGW("xrCreateInstance failed: %d", (int)r);
    g_instance = XR_NULL_HANDLE;
    pthread_mutex_unlock(&g_xr_lock);
    return JNI_FALSE;
  }

  g_has_vulkan_enable = has_vk;
  g_has_vulkan_enable2 = (!has_vk && has_vk2);
  g_hand_tracking_supported = has_hand;

  PFN_xrVoidFunction props_raw = resolve_locked("xrGetInstanceProperties");
  if (props_raw != NULL) {
    XrInstanceProperties props;
    memset(&props, 0, sizeof(props));
    props.type = XR_TYPE_INSTANCE_PROPERTIES;
    if (((PFN_xrGetInstanceProperties)props_raw)(g_instance, &props) == XR_SUCCESS) {
      LOGI("OpenXR runtime ready: %s (ver 0x%llx)", props.runtimeName,
           (unsigned long long)props.runtimeVersion);
    }
  }

  resolve_instance_fns_locked();
  query_system_locked();

  g_session_active = (g_session != XR_NULL_HANDLE);
  LOGI("OpenXR probe complete (session_active=%d, enable_xr_session=%d)",
       g_session_active, g_enable_xr_session);
  pthread_mutex_unlock(&g_xr_lock);
  return JNI_TRUE;
}

JNIEXPORT void JNICALL
Java_dev_idroid_panel_XrBridge_nativeStopProbe(JNIEnv* env, jclass clazz) {
  (void)env;
  (void)clazz;
  pthread_mutex_lock(&g_xr_lock);
  destroy_instance_locked();
  pthread_mutex_unlock(&g_xr_lock);
}

JNIEXPORT jboolean JNICALL
Java_dev_idroid_panel_XrBridge_nativeIsSessionActive(JNIEnv* env, jclass clazz) {
  (void)env;
  (void)clazz;
  pthread_mutex_lock(&g_xr_lock);
  int active = g_session_active;
  pthread_mutex_unlock(&g_xr_lock);
  return active ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_dev_idroid_panel_XrBridge_nativeHasHandTracking(JNIEnv* env, jclass clazz) {
  (void)env;
  (void)clazz;
  pthread_mutex_lock(&g_xr_lock);
  int ok = g_hand_tracking_supported;
  pthread_mutex_unlock(&g_xr_lock);
  return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_dev_idroid_panel_XrBridge_nativeHasVulkanEnable(JNIEnv* env, jclass clazz) {
  (void)env;
  (void)clazz;
  pthread_mutex_lock(&g_xr_lock);
  int ok = (g_has_vulkan_enable || g_has_vulkan_enable2);
  pthread_mutex_unlock(&g_xr_lock);
  return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jlong JNICALL
Java_dev_idroid_panel_XrBridge_nativeGetSystemId(JNIEnv* env, jclass clazz) {
  (void)env;
  (void)clazz;
  pthread_mutex_lock(&g_xr_lock);
  jlong id = (jlong)g_system_id;
  pthread_mutex_unlock(&g_xr_lock);
  return id;
}

JNIEXPORT jboolean JNICALL
Java_dev_idroid_panel_XrBridge_nativeGetHeadPose(JNIEnv* env, jclass clazz, jfloatArray outPose) {
  (void)clazz;
  if (!outPose || (*env)->GetArrayLength(env, outPose) < 7) return JNI_FALSE;
  float pose[7] = {0};
  pthread_mutex_lock(&g_xr_lock);
  int ok = locate_head_pose_locked(g_last_predicted_time, pose);
  pthread_mutex_unlock(&g_xr_lock);
  if (!ok) return JNI_FALSE;
  (*env)->SetFloatArrayRegion(env, outPose, 0, 7, pose);
  return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_dev_idroid_panel_XrBridge_nativeGetHandJoints(JNIEnv* env, jclass clazz, jint hand,
                                                   jfloatArray outJoints) {
  (void)clazz;
  const int stride = 8; /* px, py, pz, qx, qy, qz, qw, radius */
  if (!outJoints || (*env)->GetArrayLength(env, outJoints) < (jsize)(XR_HAND_JOINT_COUNT_EXT * stride)) {
    return JNI_FALSE;
  }
  XrHandJointLocationEXT joints[XR_HAND_JOINT_COUNT_EXT];
  pthread_mutex_lock(&g_xr_lock);
  int ok = locate_hand_joints_locked((int)hand, g_last_predicted_time, joints);
  pthread_mutex_unlock(&g_xr_lock);
  if (!ok) return JNI_FALSE;

  float buf[XR_HAND_JOINT_COUNT_EXT * 8];
  for (int i = 0; i < (int)XR_HAND_JOINT_COUNT_EXT; ++i) {
    float* dst = &buf[i * stride];
    dst[0] = joints[i].pose.position.x;
    dst[1] = joints[i].pose.position.y;
    dst[2] = joints[i].pose.position.z;
    dst[3] = joints[i].pose.orientation.x;
    dst[4] = joints[i].pose.orientation.y;
    dst[5] = joints[i].pose.orientation.z;
    dst[6] = joints[i].pose.orientation.w;
    dst[7] = joints[i].radius;
  }
  (*env)->SetFloatArrayRegion(env, outJoints, 0, XR_HAND_JOINT_COUNT_EXT * stride, buf);
  return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_dev_idroid_panel_XrBridge_nativeGetPinchState(JNIEnv* env, jclass clazz, jint hand,
                                                   jfloatArray outState) {
  (void)clazz;
  if (!outState || (*env)->GetArrayLength(env, outState) < 2) return JNI_FALSE;
  XrHandJointLocationEXT joints[XR_HAND_JOINT_COUNT_EXT];
  pthread_mutex_lock(&g_xr_lock);
  int ok = locate_hand_joints_locked((int)hand, g_last_predicted_time, joints);
  pthread_mutex_unlock(&g_xr_lock);
  if (!ok) return JNI_FALSE;
  float state[2] = {-1.0f, 0.0f};
  compute_pinch(joints, &state[0], &state[1]);
  (*env)->SetFloatArrayRegion(env, outState, 0, 2, state);
  return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_dev_idroid_panel_XrBridge_nativeGetStagedFrameInfo(JNIEnv* env, jclass clazz,
                                                        jintArray outInfo) {
  (void)clazz;
  if (!outInfo || (*env)->GetArrayLength(env, outInfo) < 4) return JNI_FALSE;
  jint info[4] = {0, 0, 0, 0};
  int ok = 0;
  pthread_mutex_lock(&g_xr_lock);
  if (g_staged.buffer != NULL) {
    info[0] = (jint)g_staged.width;
    info[1] = (jint)g_staged.height;
    info[2] = (jint)g_staged.stride;
    info[3] = (jint)g_staged.format;
    ok = 1;
  }
  pthread_mutex_unlock(&g_xr_lock);
  if (!ok) return JNI_FALSE;
  (*env)->SetIntArrayRegion(env, outInfo, 0, 4, info);
  return JNI_TRUE;
}
