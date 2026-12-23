// SPDX-License-Identifier: GPL-3.0-or-later
//
// Runtime-loaded OpenXR probe and session bridge for Meta Quest (Horizon OS).
// Deliberately avoids compile-time openxr.h / libopenxr_loader.so dependencies
// so standard Android/phone builds and CI succeed unchanged.

#include <android/log.h>
#include <dlfcn.h>
#include <jni.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "iDroidXR", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "iDroidXR", __VA_ARGS__)

typedef int32_t XrResult;
typedef uint64_t XrInstance;
typedef uint64_t XrSystemId;
typedef uint32_t XrStructureType;
typedef uint64_t XrVersion;
typedef uint64_t XrFlags64;
typedef void (*PFN_xrVoidFunction)(void);

typedef XrResult (*PFN_xrGetInstanceProcAddr)(XrInstance instance, const char* name, PFN_xrVoidFunction* fn);
typedef XrResult (*PFN_xrInitializeLoaderKHR)(const void* loaderInitInfo);
typedef XrResult (*PFN_xrCreateInstance)(const void* createInfo, XrInstance* instance);
typedef XrResult (*PFN_xrDestroyInstance)(XrInstance instance);
typedef XrResult (*PFN_xrGetInstanceProperties)(XrInstance instance, void* instanceProperties);

enum {
  XR_SUCCESS = 0,
  XR_NULL_HANDLE = 0,
  XR_TYPE_INSTANCE_CREATE_INFO = 3,
  XR_TYPE_INSTANCE_PROPERTIES = 32,
  XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR = 1000089000,
  XR_API_VERSION_1_0 = (1ULL << 48),
  XR_MAX_APPLICATION_NAME_SIZE = 128,
  XR_MAX_ENGINE_NAME_SIZE = 128,
  XR_MAX_RUNTIME_NAME_SIZE = 128,
};

typedef struct {
  XrStructureType type;
  const void* next;
  JavaVM* applicationVM;
  void* applicationContext;
} XrLoaderInitInfoAndroidKHR;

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

static pthread_mutex_t g_xr_lock = PTHREAD_MUTEX_INITIALIZER;
static void* g_loader = NULL;
static int g_loader_tried = 0;
static PFN_xrGetInstanceProcAddr g_get_proc = NULL;
static XrInstance g_instance = XR_NULL_HANDLE;
static int g_session_active = 0;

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

static void destroy_instance_locked(void) {
  if (g_instance != XR_NULL_HANDLE && g_get_proc != NULL) {
    PFN_xrVoidFunction raw = NULL;
    if (g_get_proc(g_instance, "xrDestroyInstance", &raw) == XR_SUCCESS && raw != NULL) {
      ((PFN_xrDestroyInstance)raw)(g_instance);
    }
  }
  g_instance = XR_NULL_HANDLE;
  g_session_active = 0;
}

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
    g_session_active = 1;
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

  PFN_xrVoidFunction create_raw = NULL;
  if (g_get_proc(XR_NULL_HANDLE, "xrCreateInstance", &create_raw) != XR_SUCCESS || create_raw == NULL) {
    LOGW("xrCreateInstance unavailable");
    pthread_mutex_unlock(&g_xr_lock);
    return JNI_FALSE;
  }

  const char* exts[] = {
      "XR_KHR_android_create_instance",
  };

  struct {
    XrStructureType type;
    const void* next;
    JavaVM* applicationVM;
    jobject applicationActivity;
  } android_ci;
  memset(&android_ci, 0, sizeof(android_ci));
  android_ci.type = 1000008000; /* XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR */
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
  ci.enabledExtensionCount = (uint32_t)(sizeof(exts) / sizeof(exts[0]));
  ci.enabledExtensionNames = exts;

  XrResult r = ((PFN_xrCreateInstance)create_raw)(&ci, &g_instance);
  if (r != XR_SUCCESS || g_instance == XR_NULL_HANDLE) {
    LOGW("xrCreateInstance failed: %d", (int)r);
    g_instance = XR_NULL_HANDLE;
    pthread_mutex_unlock(&g_xr_lock);
    return JNI_FALSE;
  }

  PFN_xrVoidFunction props_raw = NULL;
  if (g_get_proc(g_instance, "xrGetInstanceProperties", &props_raw) == XR_SUCCESS && props_raw != NULL) {
    XrInstanceProperties props;
    memset(&props, 0, sizeof(props));
    props.type = XR_TYPE_INSTANCE_PROPERTIES;
    if (((PFN_xrGetInstanceProperties)props_raw)(g_instance, &props) == XR_SUCCESS) {
      LOGI("OpenXR runtime ready: %s (ver 0x%llx)", props.runtimeName,
           (unsigned long long)props.runtimeVersion);
    }
  }

  g_session_active = 1;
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
