// SPDX-License-Identifier: GPL-3.0-or-later

// visionOS in a headset: an OpenXR session that shows the guest's picture on a large surface in
// the room and turns controllers and hands into its input (XrPresenter.java, docs/visionos.md).
//
// The pictures come from the display link as the buffers the GPU drew them into (display_sink.h).
// Each is drawn once into the surface's swapchain and its buffer given back with a fence; the
// headset's compositor draws the surface at its own rate from the swapchain's last image, so a
// slow or still guest never holds up the head's movement.
//
// A guest booted for the headset (kernel/headset_page.h) has the head's pose from here each
// frame, and its picture holds both eyes' halves. That picture is no surface in the room: it is
// shown as the eyes' own, at the pose it was drawn for, and the headset's compositor turns it to
// where the head is by then.
//
// A thread of its own has everything here: OpenXR, EGL and the calls to Java.
#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_OPENGL_ES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <android/bitmap.h>
#include <android/log.h>
#include <fcntl.h>
#include <jni.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "../../kernel/headset_page.h"
#include "display_sink.h"
#include "xr_input.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "iDroidXR", __VA_ARGS__)
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

// XrPresenter.java has the same numbers.
enum Action { kActNone, kActHome, kActCurve, kActSmaller, kActMove, kActLarger, kActRoom, kActRecenter, kActExit };
enum { kStateCurved = 1, kStateRoom = 2, kCanCurve = 4, kCanRoom = 8, kStateImmersive = 16 };
enum Ended { kEndedLeft, kEndedNoHeadset, kEndedFailed };

// How long after the headset takes this frame the guest's picture for it is in front of the eyes:
// its own frame, its compositor's and the way here, at the guest's 60 Hz. The headset's compositor
// makes up for what it is off by.
static const XrDuration kGuestLeadNs = 45000000;

enum { kMaxImages = 8, kMaxBuffers = 16, kMaxCells = 16, kViews = 2 };

// ---- the newest frame of the display link, for the presenter's thread to take ----

static pthread_mutex_t g_box = PTHREAD_MUTEX_INITIALIZER;
static int g_box_open, g_box_full;
static struct DisplaySinkFrame g_box_frame;

static int box_offer(const struct DisplaySinkFrame* frame) {
  struct DisplaySinkFrame late;
  pthread_mutex_lock(&g_box);
  if (!g_box_open) {
    pthread_mutex_unlock(&g_box);
    return 0;
  }
  const int had = g_box_full;
  if (had) late = g_box_frame;
  g_box_frame = *frame;
  g_box_full = 1;
  pthread_mutex_unlock(&g_box);
  // Never read: it is free as soon as the GPU has drawn it.
  if (had) display_sink_done(&late, late.fence, 0);
  return 1;
}

static int box_take(struct DisplaySinkFrame* frame) {
  pthread_mutex_lock(&g_box);
  const int had = g_box_full;
  if (had) *frame = g_box_frame;
  g_box_full = 0;
  pthread_mutex_unlock(&g_box);
  return had;
}

static void box_set_open(int open) {
  pthread_mutex_lock(&g_box);
  g_box_open = open;
  pthread_mutex_unlock(&g_box);
  display_set_sink(open ? box_offer : NULL);
  struct DisplaySinkFrame left;
  if (!open && box_take(&left)) display_sink_done(&left, left.fence, 0);
}

// ---- the session ----

struct Swap {
  XrSwapchain chain;
  uint32_t width, height, count;
  GLuint textures[kMaxImages], targets[kMaxImages];
  int drawn;  // it has a picture to show
};

struct HostBuffer {
  AHardwareBuffer* buffer;
  uint64_t id, used;
  EGLImageKHR image;
  GLuint texture;
};

struct Xr {
  atomic_int holds;  // Java's handle and the thread
  atomic_int stop;
  JavaVM* vm;
  JNIEnv* env;
  jobject activity, presenter;
  jmethodID on_pointer, on_action, on_state, on_view, on_ended, draw_bar, draw_wait;
  int cells[kMaxCells], cell_count;
  float bar_top;  // where the cells begin below the bar's label, 0..1

  XrInstance instance;
  XrSystemId system;
  XrSession session;
  XrSpace local, view;
  XrSessionState state;
  int running, focused, done, lost;
  XrEnvironmentBlendMode blend, blend_room;
  int has_cylinder, has_fb_room, has_hand_input, has_joints, has_fb_aim;
  int64_t format;
  int srgb;  // the swapchains encode what is written to them

  EGLDisplay display;
  EGLContext context;
  EGLSurface pbuffer;
  EGLConfig config;
  PFNEGLCREATESYNCKHRPROC create_sync;
  PFNEGLDESTROYSYNCKHRPROC destroy_sync;
  PFNEGLWAITSYNCKHRPROC wait_sync;
  PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_fence;
  PFNEGLCREATEIMAGEKHRPROC create_image;
  PFNEGLDESTROYIMAGEKHRPROC destroy_image;
  PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC client_buffer;
  PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_texture;
  GLuint vao, points, copy_external, copy_plain, shapes, bitmap_texture;
  GLint external_srgb, plain_srgb, shapes_matrix, shapes_srgb;

  XrActionSet actions;
  XrAction aim, select, grip, stick, home, recenter, buzz;
  XrPath hand_paths[2], bare_profile;
  XrSpace aim_space[2];
  int bare[2];
  XrHandTrackerEXT trackers[2];
  PFN_xrLocateHandJointsEXT locate_joints;
  PFN_xrDestroyHandTrackerEXT destroy_tracker;
  PFN_xrPassthroughLayerResumeFB room_resume;
  PFN_xrPassthroughLayerPauseFB room_pause;
  PFN_xrDestroyPassthroughLayerFB room_layer_destroy;
  PFN_xrDestroyPassthroughFB room_destroy;
  XrPassthroughFB room;
  XrPassthroughLayerFB room_layer;

  struct Swap screen, bar, eyes[kViews];
  struct HostBuffer buffers[kMaxBuffers];
  uint32_t generation;
  uint64_t used;
  int has_picture;

  struct HeadsetPage* page;  // of a guest that draws for the head; NULL: a display in the room
  Pose origin;               // the guest's, in the room
  Pose given;                // the head's pose the guest has, in the room
  Pose drawn_for;            // the head's pose the picture was drawn for, in the guest's world
  int found_swaps, view_told;

  struct Surface panel, bar_at;
  Pose head;
  int placed, flags;
  float distance;
  Vec3 grabbed;  // the panel's centre, seen from the hand that holds it
  struct Input input;
  XrTime last_time;
  int bar_state, bar_over;
};

static int ok(struct Xr* x, XrResult r, const char* what) {
  if (XR_SUCCEEDED(r)) return 1;
  char name[XR_MAX_RESULT_STRING_SIZE] = "";
  if (x->instance) xrResultToString(x->instance, r, name);
  LOGI("%s: %s (%d)", what, name, r);
  return 0;
}
#define OK(call) ok(x, call, #call)

static PFN_xrVoidFunction proc(struct Xr* x, const char* name) {
  PFN_xrVoidFunction f = NULL;
  return XR_SUCCEEDED(xrGetInstanceProcAddr(x->instance, name, &f)) ? f : NULL;
}

static Pose from_xr(XrPosef p) {
  return (Pose){{p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w},
                {p.position.x, p.position.y, p.position.z}};
}
static XrPosef to_xr(Pose p) {
  return (XrPosef){{p.q.x, p.q.y, p.q.z, p.q.w}, {p.p.x, p.p.y, p.p.z}};
}
static const XrPosef kIdentity = {{0, 0, 0, 1}, {0, 0, 0}};

// An exception of Java's has nobody here to catch it.
static void java_check(struct Xr* x) {
  if ((*x->env)->ExceptionCheck(x->env)) {
    (*x->env)->ExceptionDescribe(x->env);
    (*x->env)->ExceptionClear(x->env);
  }
}

// ---- EGL and GL ----

static const char kCopyVertex[] =
    "#version 300 es\n"
    "out vec2 uv;\n"
    "void main() {\n"
    "  vec2 p = vec2(gl_VertexID == 1 ? 2.0 : 0.0, gl_VertexID == 2 ? 2.0 : 0.0);\n"
    // The source's first row is its top, the target's its bottom.
    "  uv = vec2(p.x, 1.0 - p.y);\n"
    "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
// The pictures hold sRGB's encoded values. An sRGB target encodes what it is given, so that one
// gets them decoded. Alpha is premultiplied before the encoding in a Bitmap, after it here.
#define COPY_BODY                                                                              \
  "uniform int srgb;\n"                                                                        \
  "in vec2 uv;\n"                                                                              \
  "out vec4 color;\n"                                                                          \
  "vec3 decode(vec3 c) {\n"                                                                    \
  "  return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c));\n"          \
  "}\n"
static const char kCopyExternal[] =
    "#version 300 es\n"
    "#extension GL_OES_EGL_image_external_essl3 : require\n"
    "precision highp float;\n"
    "uniform samplerExternalOES picture;\n" COPY_BODY
    "void main() {\n"
    "  vec3 c = texture(picture, uv).rgb;\n"
    "  color = vec4(srgb == 1 ? decode(c) : c, 1.0);\n"
    "}\n";
static const char kCopyPlain[] =
    "#version 300 es\n"
    "precision highp float;\n"
    "uniform sampler2D picture;\n" COPY_BODY
    "void main() {\n"
    "  vec4 c = texture(picture, uv);\n"
    "  if (srgb == 1 && c.a > 0.0) c.rgb = decode(min(c.rgb / c.a, 1.0)) * c.a;\n"
    "  color = c;\n"
    "}\n";
// Rays (triangles) and dots (points), in the room's coordinates.
static const char kShapesVertex[] =
    "#version 300 es\n"
    "uniform mat4 matrix;\n"
    "layout(location = 0) in vec4 at;\n"  // w: a dot's size in pixels one metre away, 0 of a ray
    "layout(location = 1) in vec4 tint;\n"
    "out vec4 shade;\n"
    "flat out int dot_;\n"
    "void main() {\n"
    "  gl_Position = matrix * vec4(at.xyz, 1.0);\n"
    "  gl_PointSize = max(at.w / max(gl_Position.w, 0.05), 1.0);\n"
    "  shade = tint;\n"
    "  dot_ = at.w > 0.0 ? 1 : 0;\n"
    "}\n";
static const char kShapesFragment[] =
    "#version 300 es\n"
    "precision mediump float;\n"
    "uniform int srgb;\n"
    "in vec4 shade;\n"
    "flat in int dot_;\n"
    "out vec4 color;\n"
    "void main() {\n"
    "  float a = shade.a;\n"
    "  if (dot_ == 1) a *= 1.0 - smoothstep(0.8, 1.0, length(gl_PointCoord * 2.0 - 1.0));\n"
    "  color = vec4((srgb == 1 ? shade.rgb * shade.rgb : shade.rgb) * a, a);\n"
    "}\n";

static GLuint program(const char* vertex, const char* fragment) {
  const char* sources[2] = {vertex, fragment};
  const GLenum kinds[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
  const GLuint p = glCreateProgram();
  for (int i = 0; i < 2; ++i) {
    const GLuint s = glCreateShader(kinds[i]);
    glShaderSource(s, 1, &sources[i], NULL);
    glCompileShader(s);
    GLint good = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &good);
    if (!good) {
      char log[512] = "";
      glGetShaderInfoLog(s, sizeof log, NULL, log);
      LOGI("shader: %s", log);
    }
    glAttachShader(p, s);
    glDeleteShader(s);
  }
  glLinkProgram(p);
  GLint linked = 0;
  glGetProgramiv(p, GL_LINK_STATUS, &linked);
  if (linked) return p;
  glDeleteProgram(p);
  return 0;
}

static int has_word(const char* list, const char* word) {
  const size_t n = strlen(word);
  for (const char* at = list; at && (at = strstr(at, word)); at += n)
    if ((at == list || at[-1] == ' ') && (at[n] == ' ' || !at[n])) return 1;
  return 0;
}

static int egl_start(struct Xr* x) {
  x->display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (!eglInitialize(x->display, NULL, NULL)) return 0;
  const EGLint want[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                         EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
  EGLint n = 0;
  if (!eglChooseConfig(x->display, want, &x->config, 1, &n) || !n) return 0;
  x->context = eglCreateContext(x->display, x->config, EGL_NO_CONTEXT,
                                (EGLint[]){EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE});
  x->pbuffer = eglCreatePbufferSurface(x->display, x->config, (EGLint[]){EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE});
  if (!x->context || !x->pbuffer || !eglMakeCurrent(x->display, x->pbuffer, x->pbuffer, x->context)) return 0;
  const char* ext = eglQueryString(x->display, EGL_EXTENSIONS);
  if (has_word(ext, "EGL_ANDROID_native_fence_sync") && has_word(ext, "EGL_KHR_wait_sync")) {
    x->create_sync = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
    x->destroy_sync = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
    x->wait_sync = (PFNEGLWAITSYNCKHRPROC)eglGetProcAddress("eglWaitSyncKHR");
    x->dup_fence = (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)eglGetProcAddress("eglDupNativeFenceFDANDROID");
    if (!x->destroy_sync || !x->wait_sync || !x->dup_fence) x->create_sync = NULL;
  }
  x->create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
  x->destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
  x->client_buffer = (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress("eglGetNativeClientBufferANDROID");
  x->image_texture = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
  if (!x->create_image || !x->destroy_image || !x->client_buffer || !x->image_texture) return 0;
  x->copy_external = program(kCopyVertex, kCopyExternal);
  x->copy_plain = program(kCopyVertex, kCopyPlain);
  x->shapes = program(kShapesVertex, kShapesFragment);
  if (!x->copy_external || !x->copy_plain || !x->shapes) return 0;
  x->external_srgb = glGetUniformLocation(x->copy_external, "srgb");
  x->plain_srgb = glGetUniformLocation(x->copy_plain, "srgb");
  x->shapes_srgb = glGetUniformLocation(x->shapes, "srgb");
  x->shapes_matrix = glGetUniformLocation(x->shapes, "matrix");
  glGenVertexArrays(1, &x->vao);
  glGenBuffers(1, &x->points);
  glBindVertexArray(x->vao);
  glBindBuffer(GL_ARRAY_BUFFER, x->points);
  glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 32, (void*)0);
  glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 32, (void*)16);
  glGenTextures(1, &x->bitmap_texture);
  glBindTexture(GL_TEXTURE_2D, x->bitmap_texture);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_CULL_FACE);
  return 1;
}

static void egl_stop(struct Xr* x) {
  if (!x->display) return;
  eglMakeCurrent(x->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  if (x->pbuffer) eglDestroySurface(x->display, x->pbuffer);
  if (x->context) eglDestroyContext(x->display, x->context);
  // The display is the process's, which Android's own drawing is on as well: not terminated.
}

// ---- swapchains ----

static void swap_drop(struct Swap* s) {
  if (!s->chain) return;
  glDeleteFramebuffers((GLsizei)s->count, s->targets);
  xrDestroySwapchain(s->chain);
  memset(s, 0, sizeof *s);
}

static int swap_make(struct Xr* x, struct Swap* s, uint32_t width, uint32_t height) {
  if (s->chain && s->width == width && s->height == height) return 1;
  swap_drop(s);
  const XrSwapchainCreateInfo info = {
      .type = XR_TYPE_SWAPCHAIN_CREATE_INFO,
      .usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT,
      .format = x->format, .sampleCount = 1, .width = width, .height = height,
      .faceCount = 1, .arraySize = 1, .mipCount = 1};
  if (!OK(xrCreateSwapchain(x->session, &info, &s->chain))) {
    s->chain = XR_NULL_HANDLE;
    return 0;
  }
  s->width = width, s->height = height;
  XrSwapchainImageOpenGLESKHR images[kMaxImages];
  for (int i = 0; i < kMaxImages; ++i) images[i] = (XrSwapchainImageOpenGLESKHR){.type = XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR};
  uint32_t count = 0;
  if (!OK(xrEnumerateSwapchainImages(s->chain, kMaxImages, &count, (XrSwapchainImageBaseHeader*)images))) {
    swap_drop(s);
    return 0;
  }
  s->count = count;
  glGenFramebuffers((GLsizei)count, s->targets);
  for (uint32_t i = 0; i < count; ++i) {
    s->textures[i] = images[i].image;
    glBindFramebuffer(GL_FRAMEBUFFER, s->targets[i]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->textures[i], 0);
  }
  return 1;
}

// Binds the chain's next image to draw into. swap_end must follow where this returns 1.
static int swap_begin(struct Xr* x, struct Swap* s) {
  uint32_t i = 0;
  if (!s->chain || !OK(xrAcquireSwapchainImage(s->chain, NULL, &i))) return 0;
  const XrSwapchainImageWaitInfo wait = {.type = XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, .timeout = XR_INFINITE_DURATION};
  if (!OK(xrWaitSwapchainImage(s->chain, &wait))) {
    x->lost = 1;  // neither drawn nor given back: no way on with this session
    return 0;
  }
  glBindFramebuffer(GL_FRAMEBUFFER, s->targets[i]);
  glViewport(0, 0, (GLsizei)s->width, (GLsizei)s->height);
  return 1;
}

static void swap_end(struct Xr* x, struct Swap* s) {
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  s->drawn = OK(xrReleaseSwapchainImage(s->chain, NULL));
}

static XrSwapchainSubImage all_of(const struct Swap* s) {
  return (XrSwapchainSubImage){s->chain, {{0, 0}, {(int32_t)s->width, (int32_t)s->height}}, 0};
}

// Draws a Bitmap of Java's into the chain. Takes the local reference.
static int swap_bitmap(struct Xr* x, struct Swap* s, jobject bitmap) {
  if (!bitmap) return 0;
  int done = 0;
  AndroidBitmapInfo info;
  void* pixels = NULL;
  if (AndroidBitmap_getInfo(x->env, bitmap, &info) == 0 && info.format == ANDROID_BITMAP_FORMAT_RGBA_8888 &&
      AndroidBitmap_lockPixels(x->env, bitmap, &pixels) == 0) {
    if (swap_make(x, s, info.width, info.height) && swap_begin(x, s)) {
      glDisable(GL_BLEND);
      glUseProgram(x->copy_plain);
      glUniform1i(x->plain_srgb, x->srgb);
      glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_2D, x->bitmap_texture);
      glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)(info.stride / 4));
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)info.width, (GLsizei)info.height, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, pixels);
      glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
      glDrawArrays(GL_TRIANGLES, 0, 3);
      swap_end(x, s);
      done = s->drawn;
    }
    AndroidBitmap_unlockPixels(x->env, bitmap);
  }
  (*x->env)->DeleteLocalRef(x->env, bitmap);
  return done;
}

// ---- the guest's pictures ----

static void buffer_drop(struct Xr* x, struct HostBuffer* b) {
  if (!b->buffer) return;
  glDeleteTextures(1, &b->texture);
  x->destroy_image(x->display, b->image);
  AHardwareBuffer_release(b->buffer);
  memset(b, 0, sizeof *b);
}

static GLuint buffer_texture(struct Xr* x, const struct DisplaySinkFrame* f) {
  if (f->generation != x->generation) {  // another host: its ids begin anew
    for (int i = 0; i < kMaxBuffers; ++i) buffer_drop(x, &x->buffers[i]);
    x->generation = f->generation;
  }
  struct HostBuffer* b = &x->buffers[0];
  for (int i = 0; i < kMaxBuffers; ++i) {
    struct HostBuffer* k = &x->buffers[i];
    if (k->buffer && k->id == f->id) {
      b = k;
      break;
    }
    if (k->used < b->used) b = k;
  }
  if (b->buffer != f->buffer || b->id != f->id) {
    buffer_drop(x, b);
    const EGLImageKHR image = x->create_image(x->display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID,
                                              x->client_buffer(f->buffer),
                                              (EGLint[]){EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE});
    if (image == EGL_NO_IMAGE_KHR) {
      LOGI("cannot read the guest's buffer: EGL error 0x%x", eglGetError());
      return 0;
    }
    AHardwareBuffer_acquire(f->buffer);
    b->buffer = f->buffer, b->id = f->id, b->image = image;
    glGenTextures(1, &b->texture);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, b->texture);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    x->image_texture(GL_TEXTURE_EXTERNAL_OES, image);
  }
  b->used = ++x->used;
  return b->texture;
}

static void wait_fence(struct Xr* x, int fence) {
  if (fence < 0) return;
  if (x->create_sync) {
    const EGLSyncKHR sync = x->create_sync(x->display, EGL_SYNC_NATIVE_FENCE_ANDROID,
                                           (EGLint[]){EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fence, EGL_NONE});
    if (sync != EGL_NO_SYNC_KHR) {  // (it has the descriptor now)
      x->wait_sync(x->display, sync, 0);
      x->destroy_sync(x->display, sync);
      return;
    }
  }
  struct pollfd p = {fence, POLLIN, 0};
  poll(&p, 1, 1000);
  close(fence);
}

// What signals once everything drawn so far is done; -1 where it is done already.
static int drawn_fence(struct Xr* x) {
  if (x->create_sync) {
    const EGLSyncKHR sync = x->create_sync(x->display, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
    if (sync != EGL_NO_SYNC_KHR) {
      glFlush();  // the descriptor exists only once the fence is with the driver
      const int fence = x->dup_fence(x->display, sync);
      x->destroy_sync(x->display, sync);
      if (fence >= 0) return fence;
    }
  }
  glFinish();
  return -1;
}

// Which pose the new picture was drawn for. Without the swap's, as after a lost message, the
// compositor's latest is a frame off at most.
static void find_pose(struct Xr* x, uint32_t swap) {
  float m[16];
  const int found = headset_page_find_swap(x->page, swap, m);
  if (!found) {
    if (!__atomic_load_n(&x->page->layer_valid, __ATOMIC_ACQUIRE)) return;
    memcpy(m, x->page->layer_pose, sizeof m);
  }
  if (!pose_of_matrix(m, &x->drawn_for)) return;
  if (found && !x->found_swaps) LOGI("the guest draws for the head's pose");
  x->found_swaps |= found;
}

static void take_picture(struct Xr* x) {
  struct DisplaySinkFrame f;
  if (!box_take(&f)) return;
  // Everything that can fail comes before the fence is used up.
  const GLuint texture = buffer_texture(x, &f);
  if (!texture || !swap_make(x, &x->screen, f.width, f.height) || !swap_begin(x, &x->screen)) {
    display_sink_done(&f, f.fence, 0);
    return;
  }
  wait_fence(x, f.fence);
  glDisable(GL_BLEND);
  glUseProgram(x->copy_external);
  glUniform1i(x->external_srgb, x->srgb);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
  const int fence = drawn_fence(x);
  swap_end(x, &x->screen);
  if (!x->has_picture) LOGI("the guest's picture is in the headset: %u x %u", f.width, f.height);
  x->has_picture = 1;
  if (x->page) find_pose(x, f.swap);
  display_sink_done(&f, fence, 1);
}

// ---- starting the session ----

static int has_extension(const XrExtensionProperties* all, uint32_t n, const char* name) {
  for (uint32_t i = 0; i < n; ++i)
    if (!strcmp(all[i].extensionName, name)) return 1;
  return 0;
}

static enum Ended instance_start(struct Xr* x) {
  PFN_xrInitializeLoaderKHR init = NULL;
  if (XR_FAILED(xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", (PFN_xrVoidFunction*)&init)))
    return kEndedNoHeadset;
  const XrLoaderInitInfoAndroidKHR loader = {.type = XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR,
                                             .applicationVM = x->vm, .applicationContext = x->activity};
  if (!OK(init((const XrLoaderInitInfoBaseHeaderKHR*)&loader))) return kEndedNoHeadset;
  uint32_t n = 0;
  if (!OK(xrEnumerateInstanceExtensionProperties(NULL, 0, &n, NULL)) || !n) return kEndedNoHeadset;
  XrExtensionProperties* all = calloc(n, sizeof *all);
  if (!all) return kEndedFailed;
  for (uint32_t i = 0; i < n; ++i) all[i].type = XR_TYPE_EXTENSION_PROPERTIES;
  if (!OK(xrEnumerateInstanceExtensionProperties(NULL, n, &n, all))) n = 0;
  const char* const needed[] = {XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME, XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME};
  const char* const wanted[] = {
      XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME, XR_FB_PASSTHROUGH_EXTENSION_NAME,
      XR_EXT_HAND_TRACKING_EXTENSION_NAME, XR_EXT_HAND_INTERACTION_EXTENSION_NAME,
      XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME, XR_BD_CONTROLLER_INTERACTION_EXTENSION_NAME,
      XR_HTC_VIVE_FOCUS3_CONTROLLER_INTERACTION_EXTENSION_NAME};
  const char* names[COUNT(needed) + COUNT(wanted)];
  uint32_t used = 0;
  int missing = 0;
  for (size_t i = 0; i < COUNT(needed); ++i) {
    if (has_extension(all, n, needed[i])) names[used++] = needed[i];
    else LOGI("the headset's runtime has no %s", needed[i]), missing = 1;
  }
  int got[COUNT(wanted)];
  for (size_t i = 0; i < COUNT(wanted); ++i) {
    got[i] = has_extension(all, n, wanted[i]);
    // FB's aim is read along with the joints.
    if (i == 4) got[i] = got[i] && got[2];
    if (got[i]) names[used++] = wanted[i];
  }
  free(all);
  if (missing) return kEndedNoHeadset;
  x->has_cylinder = got[0], x->has_fb_room = got[1], x->has_joints = got[2];
  x->has_hand_input = got[3], x->has_fb_aim = got[4];
  const XrInstanceCreateInfoAndroidKHR android = {.type = XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR,
                                                  .applicationVM = x->vm, .applicationActivity = x->activity};
  XrInstanceCreateInfo info = {.type = XR_TYPE_INSTANCE_CREATE_INFO, .next = &android,
                               .enabledExtensionCount = used, .enabledExtensionNames = names};
  // 1.0: everything used here is in it, and every runtime takes it.
  info.applicationInfo.apiVersion = XR_API_VERSION_1_0;
  snprintf(info.applicationInfo.applicationName, sizeof info.applicationInfo.applicationName, "iDroid");
  if (!OK(xrCreateInstance(&info, &x->instance))) {
    x->instance = XR_NULL_HANDLE;
    return kEndedNoHeadset;
  }
  XrInstanceProperties about = {.type = XR_TYPE_INSTANCE_PROPERTIES};
  if (OK(xrGetInstanceProperties(x->instance, &about)))
    LOGI("runtime %s %u.%u.%u", about.runtimeName, XR_VERSION_MAJOR(about.runtimeVersion),
         XR_VERSION_MINOR(about.runtimeVersion), XR_VERSION_PATCH(about.runtimeVersion));
  const XrSystemGetInfo want = {.type = XR_TYPE_SYSTEM_GET_INFO, .formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY};
  if (!OK(xrGetSystem(x->instance, &want, &x->system))) return kEndedNoHeadset;
  // An extension of the runtime's need not be a feature of this headset, or allowed to this app.
  XrSystemHandTrackingPropertiesEXT hands = {.type = XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT};
  XrSystemPassthroughPropertiesFB room = {.type = XR_TYPE_SYSTEM_PASSTHROUGH_PROPERTIES_FB};
  XrSystemProperties system = {.type = XR_TYPE_SYSTEM_PROPERTIES};
  if (x->has_joints) hands.next = system.next, system.next = &hands;
  if (x->has_fb_room) room.next = system.next, system.next = &room;
  if (OK(xrGetSystemProperties(x->instance, x->system, &system))) {
    x->has_joints = x->has_joints && hands.supportsHandTracking;
    x->has_fb_room = x->has_fb_room && room.supportsPassthrough;
    LOGI("headset %s, hands %d, hand input %d, room %d, cylinder %d", system.systemName, x->has_joints,
         x->has_hand_input, x->has_fb_room, x->has_cylinder);
  }
  x->has_fb_aim = x->has_fb_aim && x->has_joints;
  return kEndedLeft;
}

// The blend modes: one that hides the room, and one that shows it behind what is transparent.
static int blend_modes(struct Xr* x) {
  XrEnvironmentBlendMode modes[8];
  uint32_t n = 0;
  if (!OK(xrEnumerateEnvironmentBlendModes(x->instance, x->system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                           COUNT(modes), &n, modes)) || !n)
    return 0;
  x->blend = modes[0];
  for (uint32_t i = 0; i < n; ++i) {
    if (modes[i] == XR_ENVIRONMENT_BLEND_MODE_OPAQUE) x->blend = modes[i];
    if (modes[i] == XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND) x->blend_room = modes[i];
  }
  return 1;
}

static int pick_format(struct Xr* x) {
  int64_t formats[64];
  uint32_t n = 0;
  if (!OK(xrEnumerateSwapchainFormats(x->session, 0, &n, NULL))) return 0;
  if (n > COUNT(formats)) return 0;
  if (!OK(xrEnumerateSwapchainFormats(x->session, n, &n, formats))) return 0;
  for (uint32_t i = 0; i < n; ++i) {
    if (formats[i] == GL_SRGB8_ALPHA8) x->format = formats[i], x->srgb = 1;
    else if (formats[i] == GL_RGBA8 && !x->srgb) x->format = formats[i];
  }
  return x->format != 0;
}

static XrPath path(struct Xr* x, const char* name) {
  XrPath p = XR_NULL_PATH;
  OK(xrStringToPath(x->instance, name, &p));
  return p;
}

static XrAction action(struct Xr* x, const char* name, const char* title, XrActionType type) {
  XrActionCreateInfo info = {.type = XR_TYPE_ACTION_CREATE_INFO, .actionType = type,
                             .countSubactionPaths = 2, .subactionPaths = x->hand_paths};
  snprintf(info.actionName, sizeof info.actionName, "%s", name);
  snprintf(info.localizedActionName, sizeof info.localizedActionName, "%s", title);
  XrAction a = XR_NULL_HANDLE;
  OK(xrCreateAction(x->actions, &info, &a));
  return a;
}

struct Binding { XrAction action; const char* path; };

// Suggests a profile's bindings. A runtime refuses all of them for one it does not know (an
// older revision of the profile, say): then those it takes are found one by one.
static void suggest(struct Xr* x, const char* profile, const struct Binding* list, size_t count) {
  XrActionSuggestedBinding all[32];
  uint32_t n = 0;
  for (size_t i = 0; i < count; ++i) {
    for (int hand = 0; hand < 2; ++hand) {
      const char* p = list[i].path;
      if ((p[0] == 'L' && hand) || (p[0] == 'R' && !hand)) continue;
      if (p[0] == 'L' || p[0] == 'R') ++p;
      char full[128];
      snprintf(full, sizeof full, "/user/hand/%s%s", hand ? "right" : "left", p);
      if (n < COUNT(all)) all[n++] = (XrActionSuggestedBinding){list[i].action, path(x, full)};
    }
  }
  XrInteractionProfileSuggestedBinding s = {.type = XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING,
                                            .interactionProfile = path(x, profile),
                                            .countSuggestedBindings = n, .suggestedBindings = all};
  if (XR_SUCCEEDED(xrSuggestInteractionProfileBindings(x->instance, &s))) return;
  uint32_t kept = 0;
  for (uint32_t i = 0; i < n; ++i) {
    all[kept] = all[i];
    s.countSuggestedBindings = kept + 1;
    if (XR_SUCCEEDED(xrSuggestInteractionProfileBindings(x->instance, &s))) ++kept;
  }
  // A refused try leaves the last accepted ones in place.
  LOGI("%s: %u of %u bindings", profile, kept, n);
}

static int input_start(struct Xr* x) {
  XrActionSetCreateInfo info = {.type = XR_TYPE_ACTION_SET_CREATE_INFO, .actionSetName = "visionos",
                                .localizedActionSetName = "visionOS"};
  if (!OK(xrCreateActionSet(x->instance, &info, &x->actions))) return 0;
  x->hand_paths[0] = path(x, "/user/hand/left");
  x->hand_paths[1] = path(x, "/user/hand/right");
  x->aim = action(x, "aim", "Point", XR_ACTION_TYPE_POSE_INPUT);
  x->select = action(x, "select", "Select", XR_ACTION_TYPE_FLOAT_INPUT);
  x->grip = action(x, "grab", "Move the display", XR_ACTION_TYPE_FLOAT_INPUT);
  x->stick = action(x, "scroll", "Scroll", XR_ACTION_TYPE_VECTOR2F_INPUT);
  x->home = action(x, "home", "Home", XR_ACTION_TYPE_BOOLEAN_INPUT);
  x->recenter = action(x, "recenter", "Bring the display here", XR_ACTION_TYPE_BOOLEAN_INPUT);
  x->buzz = action(x, "tap", "Tap", XR_ACTION_TYPE_VIBRATION_OUTPUT);
  if (!x->aim || !x->select || !x->grip || !x->stick || !x->home || !x->recenter || !x->buzz) return 0;

  // "L" and "R" before a path: of that hand alone.
  const struct Binding simple[] = {{x->aim, "/input/aim/pose"}, {x->select, "/input/select/click"},
                                   {x->recenter, "/input/menu/click"}, {x->buzz, "/output/haptic"}};
  const struct Binding touch[] = {{x->aim, "/input/aim/pose"}, {x->select, "/input/trigger/value"},
                                  {x->grip, "/input/squeeze/value"}, {x->stick, "/input/thumbstick"},
                                  {x->home, "L/input/y/click"}, {x->home, "R/input/b/click"},
                                  {x->recenter, "L/input/menu/click"}, {x->buzz, "/output/haptic"}};
  const struct Binding hand[] = {{x->aim, "/input/aim/pose"}, {x->select, "/input/aim_activate_ext/value"},
                                 {x->grip, "/input/grasp_ext/value"}};
  suggest(x, "/interaction_profiles/khr/simple_controller", simple, COUNT(simple));
  suggest(x, "/interaction_profiles/oculus/touch_controller", touch, COUNT(touch));
  suggest(x, "/interaction_profiles/bytedance/pico_neo3_controller", touch, COUNT(touch));
  suggest(x, "/interaction_profiles/bytedance/pico4_controller", touch, COUNT(touch));
  suggest(x, "/interaction_profiles/htc/vive_focus3_controller", touch, COUNT(touch));
  if (x->has_hand_input) {
    suggest(x, "/interaction_profiles/ext/hand_interaction_ext", hand, COUNT(hand));
    x->bare_profile = path(x, "/interaction_profiles/ext/hand_interaction_ext");
  }
  for (int i = 0; i < 2; ++i) {
    const XrActionSpaceCreateInfo space = {.type = XR_TYPE_ACTION_SPACE_CREATE_INFO, .action = x->aim,
                                           .subactionPath = x->hand_paths[i], .poseInActionSpace = kIdentity};
    if (!OK(xrCreateActionSpace(x->session, &space, &x->aim_space[i]))) return 0;
  }
  const XrSessionActionSetsAttachInfo attach = {.type = XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO,
                                                .countActionSets = 1, .actionSets = &x->actions};
  if (!OK(xrAttachSessionActionSets(x->session, &attach))) return 0;
  if (x->has_joints) {
    PFN_xrCreateHandTrackerEXT create = (PFN_xrCreateHandTrackerEXT)proc(x, "xrCreateHandTrackerEXT");
    x->locate_joints = (PFN_xrLocateHandJointsEXT)proc(x, "xrLocateHandJointsEXT");
    x->destroy_tracker = (PFN_xrDestroyHandTrackerEXT)proc(x, "xrDestroyHandTrackerEXT");
    for (int i = 0; create && x->locate_joints && x->destroy_tracker && i < 2; ++i) {
      const XrHandTrackerCreateInfoEXT t = {.type = XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT,
                                            .hand = i ? XR_HAND_RIGHT_EXT : XR_HAND_LEFT_EXT,
                                            .handJointSet = XR_HAND_JOINT_SET_DEFAULT_EXT};
      // Refused where the user did not allow it: controllers still work.
      if (!OK(create(x->session, &t, &x->trackers[i]))) x->trackers[i] = XR_NULL_HANDLE;
    }
  }
  return 1;
}

static void room_start(struct Xr* x) {
  if (!x->has_fb_room) return;
  PFN_xrCreatePassthroughFB create = (PFN_xrCreatePassthroughFB)proc(x, "xrCreatePassthroughFB");
  PFN_xrCreatePassthroughLayerFB layer = (PFN_xrCreatePassthroughLayerFB)proc(x, "xrCreatePassthroughLayerFB");
  x->room_resume = (PFN_xrPassthroughLayerResumeFB)proc(x, "xrPassthroughLayerResumeFB");
  x->room_pause = (PFN_xrPassthroughLayerPauseFB)proc(x, "xrPassthroughLayerPauseFB");
  x->room_layer_destroy = (PFN_xrDestroyPassthroughLayerFB)proc(x, "xrDestroyPassthroughLayerFB");
  x->room_destroy = (PFN_xrDestroyPassthroughFB)proc(x, "xrDestroyPassthroughFB");
  const XrPassthroughCreateInfoFB info = {.type = XR_TYPE_PASSTHROUGH_CREATE_INFO_FB,
                                          .flags = XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB};
  if (!create || !layer || !x->room_resume || !x->room_pause || !x->room_layer_destroy || !x->room_destroy ||
      !OK(create(x->session, &info, &x->room))) {
    x->room = XR_NULL_HANDLE;
    return;
  }
  const XrPassthroughLayerCreateInfoFB of = {
      .type = XR_TYPE_PASSTHROUGH_LAYER_CREATE_INFO_FB, .passthrough = x->room,
      .flags = x->flags & kStateRoom ? XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB : 0,
      .purpose = XR_PASSTHROUGH_LAYER_PURPOSE_RECONSTRUCTION_FB};
  if (!OK(layer(x->session, &of, &x->room_layer))) x->room_layer = XR_NULL_HANDLE;
}

static int session_start(struct Xr* x) {
  if (!blend_modes(x)) return 0;
  PFN_xrGetOpenGLESGraphicsRequirementsKHR require =
      (PFN_xrGetOpenGLESGraphicsRequirementsKHR)proc(x, "xrGetOpenGLESGraphicsRequirementsKHR");
  XrGraphicsRequirementsOpenGLESKHR versions = {.type = XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
  if (!require || !OK(require(x->instance, x->system, &versions))) return 0;
  if (!egl_start(x)) {
    LOGI("no OpenGL ES 3 context: EGL error 0x%x", eglGetError());
    return 0;
  }
  const XrGraphicsBindingOpenGLESAndroidKHR gl = {.type = XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR,
                                                  .display = x->display, .config = x->config, .context = x->context};
  const XrSessionCreateInfo info = {.type = XR_TYPE_SESSION_CREATE_INFO, .next = &gl, .systemId = x->system};
  if (!OK(xrCreateSession(x->instance, &info, &x->session))) {
    x->session = XR_NULL_HANDLE;
    return 0;
  }
  XrReferenceSpaceCreateInfo space = {.type = XR_TYPE_REFERENCE_SPACE_CREATE_INFO,
                                      .referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL,
                                      .poseInReferenceSpace = kIdentity};
  if (!OK(xrCreateReferenceSpace(x->session, &space, &x->local))) return 0;
  space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
  if (!OK(xrCreateReferenceSpace(x->session, &space, &x->view))) return 0;
  if (!pick_format(x) || !input_start(x)) return 0;
  room_start(x);
  XrViewConfigurationView views[kViews] = {{.type = XR_TYPE_VIEW_CONFIGURATION_VIEW},
                                           {.type = XR_TYPE_VIEW_CONFIGURATION_VIEW}};
  uint32_t n = 0;
  if (!OK(xrEnumerateViewConfigurationViews(x->instance, x->system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                            kViews, &n, views)) || n != kViews)
    return 0;
  for (int i = 0; i < kViews; ++i)
    if (!swap_make(x, &x->eyes[i], views[i].recommendedImageRectWidth, views[i].recommendedImageRectHeight)) return 0;
  // What this headset has none of is not offered.
  if (x->has_cylinder) x->flags |= kCanCurve;
  else x->flags &= ~kStateCurved;
  if (x->room_layer || x->blend_room) x->flags |= kCanRoom;
  else x->flags &= ~kStateRoom;
  // The guest's world is all around: it has no shape, no size, and nothing to see through.
  if (x->page) x->flags = kStateImmersive;
  return 1;
}

static void session_stop(struct Xr* x) {
  if (x->page) {
    // On the panel the guest is seen from where its world begins, level.
    const struct HeadsetPose level = {{0, 0, 0, 0}, {0, 0, 0, 1}};
    headset_page_put_pose(x->page, &level);
  }
  for (int i = 0; i < kMaxBuffers; ++i) buffer_drop(x, &x->buffers[i]);
  swap_drop(&x->screen);
  swap_drop(&x->bar);
  for (int i = 0; i < kViews; ++i) swap_drop(&x->eyes[i]);
  if (x->room_layer) x->room_layer_destroy(x->room_layer);
  if (x->room) x->room_destroy(x->room);
  for (int i = 0; i < 2; ++i)
    if (x->trackers[i]) x->destroy_tracker(x->trackers[i]);
  if (x->session) xrDestroySession(x->session);  // and its spaces
  if (x->instance) xrDestroyInstance(x->instance);  // and the actions
  egl_stop(x);
}

// ---- the panel in the room ----

// Until the guest's first picture there is a display in the room that says so.
static int immersive(const struct Xr* x) { return x->page && x->has_picture; }

static void bend(struct Xr* x) {
  const int curved = (x->flags & kStateCurved) != 0;
  x->panel.radius = curved ? bend_radius(x->panel.width, x->distance) : 0;
  x->panel.height = x->panel.width * 9 / 16;
  if (x->has_picture && x->screen.width) x->panel.height = x->panel.width * x->screen.height / x->screen.width;
  // The bar: below the picture, as large to the eye wherever that is, a little nearer.
  x->bar_at.width = 0.42f * x->distance;
  x->bar_at.height = x->bar.width ? x->bar_at.width * x->bar.height / x->bar.width : 0;
  const float below = x->panel.height / 2 + x->bar_at.height / 2 + 0.02f * x->distance;
  x->bar_at.pose.q = x->panel.pose.q;
  x->bar_at.pose.p = pose_out(x->panel.pose, v3(0, -below, 0.03f * x->distance));
  // In the guest's world it lies low, out of the windows' way, tilted up to the eyes.
  if (immersive(x)) {
    x->bar_at.pose.p = v3_add(x->panel.pose.p, v3(0, -0.5f * x->distance, 0));
    x->bar_at.pose.q = face(x->bar_at.pose.p, v3_add(x->panel.pose.p, q_rot(x->panel.pose.q, v3(0, 0, x->distance))));
  }
}

static void place(struct Xr* x, Vec3 at) {
  const Vec3 from = v3_sub(at, x->head.p);
  const float len = v3_len(from);
  x->distance = clampf(len, kMinDistanceCm / 100.0f, kMaxDistanceCm / 100.0f);
  x->panel.pose.p = len > 1e-3f ? v3_add(x->head.p, v3_mul(from, x->distance / len)) : ahead(x->head, x->distance);
  x->panel.pose.q = face(x->panel.pose.p, x->head.p);
}

static void tell_state(struct Xr* x) {
  (*x->env)->CallVoidMethod(x->env, x->presenter, x->on_state, (jint)x->flags, (jfloat)x->panel.width);
  java_check(x);
}

static void act(struct Xr* x, int what) {
  switch (what) {
    case kActCurve:
      if (x->flags & kCanCurve) x->flags ^= kStateCurved;
      break;
    case kActSmaller:
    case kActLarger:
      if (x->flags & kStateImmersive) return;
      x->panel.width = clampf(x->panel.width * (what == kActLarger ? 1.15f : 1 / 1.15f), kMinWidth, kMaxWidth);
      break;
    case kActRoom:
      if (!(x->flags & kCanRoom)) return;
      x->flags ^= kStateRoom;
      if (x->room_layer) {
        if (x->flags & kStateRoom) OK(x->room_resume(x->room_layer));
        else OK(x->room_pause(x->room_layer));
      }
      break;
    case kActRecenter:
      x->origin = guest_origin(x->head);
      place(x, ahead(x->head, x->distance));
      return;
    default:
      (*x->env)->CallVoidMethod(x->env, x->presenter, x->on_action, (jint)what);
      java_check(x);
      return;
  }
  tell_state(x);
}

static void buzz(struct Xr* x, int hand, float strength) {
  if (x->bare[hand]) return;
  const XrHapticVibration v = {.type = XR_TYPE_HAPTIC_VIBRATION, .amplitude = strength,
                               .duration = 12000000, .frequency = XR_FREQUENCY_UNSPECIFIED};
  const XrHapticActionInfo info = {.type = XR_TYPE_HAPTIC_ACTION_INFO, .action = x->buzz,
                                   .subactionPath = x->hand_paths[hand]};
  xrApplyHapticFeedback(x->session, &info, (const XrHapticBaseHeader*)&v);
}

// ---- input ----

struct Pointing {
  struct Hand hand;
  Pose aim;
  float reach;  // how far the ray goes to what it meets
  int seen;     // its aim is known, whatever it meets
  XrHandJointLocationEXT joints[XR_HAND_JOINT_COUNT_EXT];
  int has_joints;
};

static float read_float(struct Xr* x, XrAction a, int hand) {
  const XrActionStateGetInfo get = {.type = XR_TYPE_ACTION_STATE_GET_INFO, .action = a,
                                    .subactionPath = x->hand_paths[hand]};
  XrActionStateFloat s = {.type = XR_TYPE_ACTION_STATE_FLOAT};
  return XR_SUCCEEDED(xrGetActionStateFloat(x->session, &get, &s)) && s.isActive ? s.currentState : 0;
}

static int clicked(struct Xr* x, XrAction a, int hand) {
  const XrActionStateGetInfo get = {.type = XR_TYPE_ACTION_STATE_GET_INFO, .action = a,
                                    .subactionPath = x->hand_paths[hand]};
  XrActionStateBoolean s = {.type = XR_TYPE_ACTION_STATE_BOOLEAN};
  return XR_SUCCEEDED(xrGetActionStateBoolean(x->session, &get, &s)) && s.isActive && s.changedSinceLastSync &&
         s.currentState;
}

static void read_hand(struct Xr* x, int i, XrTime time, struct Pointing* p) {
  const XrSpaceLocationFlags valid = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
  memset(p, 0, sizeof *p);
  const XrActionStateGetInfo get = {.type = XR_TYPE_ACTION_STATE_GET_INFO, .action = x->aim,
                                    .subactionPath = x->hand_paths[i]};
  XrActionStatePose pose = {.type = XR_TYPE_ACTION_STATE_POSE};
  XrSpaceLocation at = {.type = XR_TYPE_SPACE_LOCATION};
  if (XR_SUCCEEDED(xrGetActionStatePose(x->session, &get, &pose)) && pose.isActive &&
      XR_SUCCEEDED(xrLocateSpace(x->aim_space[i], x->local, time, &at)) && (at.locationFlags & valid) == valid) {
    p->seen = 1;
    p->aim = from_xr(at.pose);
    p->hand.bare = x->bare[i];
    p->hand.select = read_float(x, x->select, i);
    p->hand.grip = read_float(x, x->grip, i);
    const XrActionStateGetInfo stick = {.type = XR_TYPE_ACTION_STATE_GET_INFO, .action = x->stick,
                                        .subactionPath = x->hand_paths[i]};
    XrActionStateVector2f s = {.type = XR_TYPE_ACTION_STATE_VECTOR2F};
    if (XR_SUCCEEDED(xrGetActionStateVector2f(x->session, &stick, &s)) && s.isActive) p->hand.stick = s.currentState.y;
  }
  if (!x->trackers[i]) return;
  XrHandTrackingAimStateFB fb = {.type = XR_TYPE_HAND_TRACKING_AIM_STATE_FB};
  XrHandJointLocationsEXT joints = {.type = XR_TYPE_HAND_JOINT_LOCATIONS_EXT, .next = x->has_fb_aim ? &fb : NULL,
                                    .jointCount = XR_HAND_JOINT_COUNT_EXT, .jointLocations = p->joints};
  const XrHandJointsLocateInfoEXT where = {.type = XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT, .baseSpace = x->local,
                                           .time = time};
  if (XR_FAILED(x->locate_joints(x->trackers[i], &where, &joints)) || !joints.isActive) return;
  p->has_joints = 1;
  // A runtime without the hands' interaction profile says what a hand does here.
  if (x->has_fb_aim && !x->has_hand_input && !p->seen && (fb.status & XR_HAND_TRACKING_AIM_VALID_BIT_FB)) {
    p->seen = 1;
    p->aim = from_xr(fb.aimPose);
    p->hand.bare = 1;
    // The pinch that opens the headset's own menu is not the guest's.
    p->hand.select = fb.status & XR_HAND_TRACKING_AIM_SYSTEM_GESTURE_BIT_FB ? 0 : fb.pinchStrengthIndex;
  }
}

static void point(struct Xr* x, struct Pointing* p) {
  p->hand.active = p->seen;
  p->reach = 3;
  if (!p->seen) return;
  const Vec3 dir = q_rot(p->aim.q, v3(0, 0, -1));
  float u, v, t;
  if (x->bar.drawn && surface_hit(&x->bar_at, p->aim.p, dir, &u, &v, &t) == 1 && v >= x->bar_top) {
    p->hand.target = kBar, p->hand.u = u, p->hand.v = v, p->reach = t;
    const int cell = (int)(u * x->cell_count);
    p->hand.action = x->cells[cell < x->cell_count ? cell : x->cell_count - 1];
    return;
  }
  if (immersive(x)) {
    // Seen from the pose the guest has now, as that is where it sends the ray from. What the ray
    // meets there only the guest knows, and shows.
    if (!aim_uv(x->given, p->aim.p, dir, x->page->tangent, &u, &v)) return;
    p->hand.target = kScreen, p->hand.u = u, p->hand.v = v;
    p->hand.grip = 0;  // there is no display to take hold of
    return;
  }
  const int hit = surface_hit(&x->panel, p->aim.p, dir, &u, &v, &t);
  if (hit < 0) return;
  // Past its edges too: a drag goes on there.
  p->hand.target = kScreen, p->hand.u = u, p->hand.v = v;
  if (hit) p->reach = t;
}

static void tell_pointer(struct Xr* x, const struct Event* e) {
  (*x->env)->CallVoidMethod(x->env, x->presenter, x->on_pointer, (jint)e->kind, (jfloat)e->u, (jfloat)e->v,
                            (jfloat)e->turn);
  java_check(x);
}

static void cancel_input(struct Xr* x) {
  struct Event events[kMaxEvents];
  const int n = input_cancel(&x->input, events);
  for (int i = 0; i < n; ++i)
    if (events[i].kind == kEventCancel) tell_pointer(x, &events[i]);
}

static void do_input(struct Xr* x, struct Pointing hands[2], float dt) {
  for (int i = 0; i < 2; ++i) {
    if (clicked(x, x->home, i)) act(x, kActHome);
    if (clicked(x, x->recenter, i)) act(x, kActRecenter);
  }
  struct Hand in[2] = {hands[0].hand, hands[1].hand};
  struct Event events[kMaxEvents];
  const float aspect = immersive(x) ? x->page->tangent[0] / x->page->tangent[1] : x->panel.width / x->panel.height;
  const int n = input_step(&x->input, in, dt, aspect, events);
  hands[0].hand = in[0], hands[1].hand = in[1];
  for (int i = 0; i < n; ++i) {
    const struct Event* e = &events[i];
    switch (e->kind) {
      case kEventAction:
        buzz(x, e->hand, 0.4f);
        act(x, e->action);
        break;
      case kEventGrab:
        buzz(x, e->hand, 0.3f);
        x->grabbed = pose_in(hands[e->hand].aim, x->panel.pose.p);
        break;
      case kEventDrop:
        break;
      case kEventDown:
        buzz(x, e->hand, 0.4f);
        tell_pointer(x, e);
        break;
      default:
        tell_pointer(x, e);
    }
  }
  const int g = x->input.grabber;
  if (g >= 0 && hands[g].seen) {
    // The stick pulls and pushes what is held.
    const float push = fabsf(hands[g].hand.stick) > 0.25f ? hands[g].hand.stick * 1.5f * dt : 0;
    const float len = v3_len(x->grabbed);
    if (len > 0.01f) x->grabbed = v3_mul(x->grabbed, fmaxf(len + push, 0.3f) / len);
    place(x, pose_out(hands[g].aim, x->grabbed));
  }
}

// ---- drawing ----

struct Vertex { float x, y, z, size, r, g, b, a; };
struct Shapes {
  struct Vertex rays[2 * 6], dots[2 * (XR_HAND_JOINT_COUNT_EXT + 2)];
  int ray_count, dot_count;
};

static struct Vertex vertex(Vec3 p, float size, float grey, float a) {
  return (struct Vertex){p.x, p.y, p.z, size, grey, grey, grey, a};
}

static void shapes_of(struct Xr* x, const struct Pointing hands[2], float pixels, struct Shapes* s) {
  s->ray_count = s->dot_count = 0;
  for (int i = 0; i < 2; ++i) {
    const struct Pointing* p = &hands[i];
    // One's own hands are seen where the room is.
    if (p->has_joints && !(x->flags & kStateRoom) && (p->hand.bare || !p->seen))
      for (int k = 0; k < XR_HAND_JOINT_COUNT_EXT; ++k)
        if (p->joints[k].locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)
          s->dots[s->dot_count++] = vertex(from_xr(p->joints[k].pose).p, p->joints[k].radius * 2 * pixels, 0.75f, 0.8f);
    if (!p->seen) continue;
    const Vec3 dir = q_rot(p->aim.q, v3(0, 0, -1));
    const int on = p->hand.target == kBar ||
                   (!immersive(x) && p->hand.target == kScreen && p->hand.u >= 0 && p->hand.u <= 1 && p->hand.v >= 0 && p->hand.v <= 1);
    const int pressed = x->input.hands[i].selecting;
    const Vec3 from = v3_add(p->aim.p, v3_mul(dir, 0.04f));
    const Vec3 to = v3_add(p->aim.p, v3_mul(dir, on ? p->reach : 1.2f));
    Vec3 side = v3_cross(dir, v3_sub(x->head.p, from));
    const float len = v3_len(side);
    if (len > 1e-4f) {
      side = v3_mul(side, 1 / len);
      const float a = on ? 0.7f : 0.35f, end = on ? 0.25f : 0;
      const Vec3 a0 = v3_add(from, v3_mul(side, 0.0025f)), a1 = v3_sub(from, v3_mul(side, 0.0025f));
      const Vec3 b0 = v3_add(to, v3_mul(side, 0.0015f)), b1 = v3_sub(to, v3_mul(side, 0.0015f));
      const struct Vertex ray[6] = {vertex(a0, 0, 1, a), vertex(a1, 0, 1, a), vertex(b0, 0, 1, end),
                                    vertex(b0, 0, 1, end), vertex(a1, 0, 1, a), vertex(b1, 0, 1, end)};
      memcpy(&s->rays[s->ray_count], ray, sizeof ray);
      s->ray_count += 6;
    }
    if (on) {
      // As large to the eye at any distance, and dark around, to be seen on white as well.
      const float size = (pressed ? 0.008f : 0.012f) * p->reach * pixels;
      s->dots[s->dot_count++] = vertex(to, size * 1.4f, 0, 0.5f);
      s->dots[s->dot_count++] = vertex(to, size, 1, 0.95f);
    }
  }
}

// Column by column, as GL takes it: the eye's projection times the room as the eye sees it.
static void eye_matrix(const XrView* view, float m[16]) {
  const float l = tanf(view->fov.angleLeft), r = tanf(view->fov.angleRight);
  const float d = tanf(view->fov.angleDown), u = tanf(view->fov.angleUp), near = 0.02f;
  const Pose eye = from_xr(view->pose);
  const Vec3 axes[3] = {q_rot(q_conj(eye.q), v3(1, 0, 0)), q_rot(q_conj(eye.q), v3(0, 1, 0)),
                        q_rot(q_conj(eye.q), v3(0, 0, 1))};
  const Vec3 origin = pose_in(eye, v3(0, 0, 0));
  for (int c = 0; c < 4; ++c) {
    const Vec3 a = c < 3 ? axes[c] : origin;
    const float w = c < 3 ? 0 : 1;
    m[4 * c] = 2 / (r - l) * a.x + (r + l) / (r - l) * a.z;
    m[4 * c + 1] = 2 / (u - d) * a.y + (u + d) / (u - d) * a.z;
    m[4 * c + 2] = -a.z - 2 * near * w;  // no far plane
    m[4 * c + 3] = -a.z;
  }
}

static int draw_eyes(struct Xr* x, const XrView views[kViews], const struct Pointing hands[2]) {
  // A dot's pixels for a metre at a metre: the points are round, so one scale for both ways.
  const float pixels = (float)x->eyes[0].height / (tanf(views[0].fov.angleUp) - tanf(views[0].fov.angleDown));
  struct Shapes s;
  shapes_of(x, hands, pixels, &s);
  if (!s.ray_count && !s.dot_count) return 0;
  for (int i = 0; i < kViews; ++i) {
    if (!swap_begin(x, &x->eyes[i])) return 0;
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    float m[16];
    eye_matrix(&views[i], m);
    glUseProgram(x->shapes);
    glUniformMatrix4fv(x->shapes_matrix, 1, GL_FALSE, m);
    glUniform1i(x->shapes_srgb, x->srgb);
    glBindBuffer(GL_ARRAY_BUFFER, x->points);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    if (s.ray_count) {
      glBufferData(GL_ARRAY_BUFFER, s.ray_count * (GLsizeiptr)sizeof s.rays[0], s.rays, GL_STREAM_DRAW);
      glDrawArrays(GL_TRIANGLES, 0, s.ray_count);
    }
    if (s.dot_count) {
      glBufferData(GL_ARRAY_BUFFER, s.dot_count * (GLsizeiptr)sizeof s.dots[0], s.dots, GL_STREAM_DRAW);
      glDrawArrays(GL_POINTS, 0, s.dot_count);
    }
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    swap_end(x, &x->eyes[i]);
  }
  return 1;
}

static void draw_bar(struct Xr* x, const struct Pointing hands[2]) {
  int over = 0;
  const struct Hand* h = &hands[x->input.primary].hand;
  if (h->active && h->target == kBar) over = h->action;
  if (x->input.grabber >= 0) over = kActMove;
  if (x->bar.drawn && x->bar_state == x->flags && x->bar_over == over) return;
  jobject bitmap = (*x->env)->CallObjectMethod(x->env, x->presenter, x->draw_bar, (jint)x->flags, (jint)over);
  java_check(x);
  if (swap_bitmap(x, &x->bar, bitmap)) x->bar_state = x->flags, x->bar_over = over;
}

// The head's pose for the guest's next frame. Its world begins where the head first was.
static void give_pose(struct Xr* x, XrTime time) {
  const XrSpaceLocationFlags valid = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
  XrSpaceLocation head = {.type = XR_TYPE_SPACE_LOCATION};
  x->given = x->head;
  if (XR_SUCCEEDED(xrLocateSpace(x->view, x->local, time + kGuestLeadNs, &head)) &&
      (head.locationFlags & valid) == valid)
    x->given = from_xr(head.pose);
  const Pose in_guest = pose_mul(pose_inv(x->origin), x->given);
  const struct HeadsetPose pose = {{in_guest.p.x, in_guest.p.y, in_guest.p.z, 0},
                                   {in_guest.q.x, in_guest.q.y, in_guest.q.z, in_guest.q.w}};
  for (int i = 0; i < 4; ++i)
    if (!isfinite(pose.position[i]) || !isfinite(pose.orientation[i])) return;
  headset_page_put_pose(x->page, &pose);
}

// The eyes' halves of the guest's picture, where they were drawn for.
static void immersive_views(struct Xr* x, XrCompositionLayerProjectionView out[kViews]) {
  const Pose head = pose_mul(x->origin, x->drawn_for);
  const float across = atanf(x->page->tangent[0]), upright = atanf(x->page->tangent[1]);
  for (int i = 0; i < kViews; ++i) {
    const Pose eye = {{0, 0, 0, 1}, {x->page->eye_x[i], 0, 0}};
    XrSwapchainSubImage half = all_of(&x->screen);
    half.imageRect.extent.width /= 2;
    half.imageRect.offset.x = i * half.imageRect.extent.width;
    out[i] = (XrCompositionLayerProjectionView){.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW,
                                                .pose = to_xr(pose_mul(head, eye)),
                                                .fov = {-across, across, upright, -upright}, .subImage = half};
  }
}

// What the guest's next start is to draw for: how far this person's eyes are apart, and the
// widest angles of this headset's.
static void tell_view(struct Xr* x, const XrView views[kViews]) {
  if (x->view_told) return;
  x->view_told = 1;
  float across = 0, upright = 0;
  for (int i = 0; i < kViews; ++i) {
    const XrFovf* f = &views[i].fov;
    across = fmaxf(across, fmaxf(fabsf(tanf(f->angleLeft)), fabsf(tanf(f->angleRight))));
    upright = fmaxf(upright, fmaxf(fabsf(tanf(f->angleUp)), fabsf(tanf(f->angleDown))));
  }
  const float apart = v3_len(v3_sub(from_xr(views[0].pose).p, from_xr(views[1].pose).p));
  (*x->env)->CallVoidMethod(x->env, x->presenter, x->on_view, (jfloat)apart, (jfloat)across, (jfloat)upright);
  java_check(x);
}

static void frame(struct Xr* x) {
  XrFrameState now = {.type = XR_TYPE_FRAME_STATE};
  if (!OK(xrWaitFrame(x->session, NULL, &now)) || !OK(xrBeginFrame(x->session, NULL))) {
    x->lost = 1;
    return;
  }
  const float dt = x->last_time ? clampf((float)(now.predictedDisplayTime - x->last_time) * 1e-9f, 0, 0.1f) : 0;
  x->last_time = now.predictedDisplayTime;
  const XrCompositionLayerBaseHeader* layers[4];
  uint32_t count = 0;
  XrCompositionLayerPassthroughFB room = {.type = XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB,
                                          .flags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT,
                                          .layerHandle = x->room_layer};
  XrCompositionLayerQuad flat = {.type = XR_TYPE_COMPOSITION_LAYER_QUAD}, bar = flat;
  XrCompositionLayerCylinderKHR bent = {.type = XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
  XrCompositionLayerProjectionView eyes[kViews], world_eyes[kViews];
  XrCompositionLayerProjection world = {.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION, .space = x->local,
                                        .viewCount = kViews, .views = world_eyes};
  XrCompositionLayerProjection shapes = {.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION,
                                         .layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT,
                                         .space = x->local, .viewCount = kViews, .views = eyes};
  const XrTime time = now.predictedDisplayTime;
  const int show_room = (x->flags & kStateRoom) != 0;

  if (now.shouldRender) {
    const XrSpaceLocationFlags valid = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    XrSpaceLocation head = {.type = XR_TYPE_SPACE_LOCATION};
    if (XR_SUCCEEDED(xrLocateSpace(x->view, x->local, time, &head)) && (head.locationFlags & valid) == valid) {
      x->head = from_xr(head.pose);
      if (!x->placed) {
        place(x, ahead(x->head, x->distance)), x->placed = 1;
        x->origin = guest_origin(x->head);
      }
      if (x->page) give_pose(x, time);
    }
    take_picture(x);
    if (!x->screen.drawn) {
      jobject bitmap = (*x->env)->CallObjectMethod(x->env, x->presenter, x->draw_wait);
      java_check(x);
      swap_bitmap(x, &x->screen, bitmap);
    }
    bend(x);
    struct Pointing hands[2];
    memset(hands, 0, sizeof hands);
    const XrActiveActionSet active = {x->actions, XR_NULL_PATH};
    const XrActionsSyncInfo sync = {.type = XR_TYPE_ACTIONS_SYNC_INFO, .countActiveActionSets = 1,
                                    .activeActionSets = &active};
    if (x->focused && x->placed && xrSyncActions(x->session, &sync) == XR_SUCCESS) {
      for (int i = 0; i < 2; ++i) {
        read_hand(x, i, time, &hands[i]);
        point(x, &hands[i]);
      }
      do_input(x, hands, dt);
      bend(x);  // where the input moved it
    }
    draw_bar(x, hands);
    bend(x);  // the bar's shape is known once it is drawn

    if (show_room && x->room_layer) layers[count++] = (const XrCompositionLayerBaseHeader*)&room;
    if (x->placed && x->screen.drawn) {
      if (immersive(x)) {
        immersive_views(x, world_eyes);
        layers[count++] = (const XrCompositionLayerBaseHeader*)&world;
      } else if (x->panel.radius > 0) {
        bent.space = x->local;
        bent.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        bent.subImage = all_of(&x->screen);
        bent.pose = to_xr((Pose){x->panel.pose.q, pose_out(x->panel.pose, v3(0, 0, x->panel.radius))});
        bent.radius = x->panel.radius;
        bent.centralAngle = x->panel.width / x->panel.radius;
        bent.aspectRatio = x->panel.width / x->panel.height;
        layers[count++] = (const XrCompositionLayerBaseHeader*)&bent;
      } else {
        flat.space = x->local;
        flat.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        flat.subImage = all_of(&x->screen);
        flat.pose = to_xr(x->panel.pose);
        flat.size = (XrExtent2Df){x->panel.width, x->panel.height};
        layers[count++] = (const XrCompositionLayerBaseHeader*)&flat;
      }
    }
    if (x->placed && x->bar.drawn) {
      bar.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
      bar.space = x->local;
      bar.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
      bar.subImage = all_of(&x->bar);
      bar.pose = to_xr(x->bar_at.pose);
      bar.size = (XrExtent2Df){x->bar_at.width, x->bar_at.height};
      layers[count++] = (const XrCompositionLayerBaseHeader*)&bar;
    }
    XrView views[kViews] = {{.type = XR_TYPE_VIEW}, {.type = XR_TYPE_VIEW}};
    XrViewState state = {.type = XR_TYPE_VIEW_STATE};
    const XrViewLocateInfo where = {.type = XR_TYPE_VIEW_LOCATE_INFO, .displayTime = time, .space = x->local,
                                    .viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO};
    uint32_t n = 0;
    if (XR_SUCCEEDED(xrLocateViews(x->session, &where, &state, kViews, &n, views)) && n == kViews &&
        (state.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) &&
        (state.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT)) {
      tell_view(x, views);
      if (draw_eyes(x, views, hands)) {
        for (int i = 0; i < kViews; ++i)
          eyes[i] = (XrCompositionLayerProjectionView){.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW,
                                                       .pose = views[i].pose, .fov = views[i].fov,
                                                       .subImage = all_of(&x->eyes[i])};
        layers[count++] = (const XrCompositionLayerBaseHeader*)&shapes;
      }
    }
  }
  const XrFrameEndInfo end = {
      .type = XR_TYPE_FRAME_END_INFO, .displayTime = time,
      .environmentBlendMode = show_room && !x->room_layer && x->blend_room ? x->blend_room : x->blend,
      .layerCount = count, .layers = layers};
  if (!OK(xrEndFrame(x->session, &end))) x->lost = 1;
}

// ---- the thread ----

static void profiles_changed(struct Xr* x) {
  for (int i = 0; i < 2; ++i) {
    XrInteractionProfileState s = {.type = XR_TYPE_INTERACTION_PROFILE_STATE};
    if (!OK(xrGetCurrentInteractionProfile(x->session, x->hand_paths[i], &s))) continue;
    x->bare[i] = s.interactionProfile != XR_NULL_PATH && s.interactionProfile == x->bare_profile;
    char name[XR_MAX_PATH_LENGTH] = "none";
    uint32_t n = 0;
    if (s.interactionProfile != XR_NULL_PATH)
      xrPathToString(x->instance, s.interactionProfile, sizeof name, &n, name);
    LOGI("%s hand: %s", i ? "right" : "left", name);
  }
}

static void poll_events(struct Xr* x) {
  for (;;) {
    XrEventDataBuffer e = {.type = XR_TYPE_EVENT_DATA_BUFFER};
    const XrResult r = xrPollEvent(x->instance, &e);
    if (r == XR_EVENT_UNAVAILABLE) return;
    if (!ok(x, r, "xrPollEvent")) {
      x->lost = 1;
      return;
    }
    if (e.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
      x->lost = 1;
    } else if (e.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) {
      profiles_changed(x);
    } else if (e.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
      x->state = ((const XrEventDataSessionStateChanged*)&e)->state;
      LOGI("session state %d", x->state);
      const int focused = x->state == XR_SESSION_STATE_FOCUSED;
      if (x->focused && !focused) cancel_input(x);
      x->focused = focused;
      if (x->state == XR_SESSION_STATE_READY) {
        const XrSessionBeginInfo begin = {.type = XR_TYPE_SESSION_BEGIN_INFO,
                                          .primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO};
        x->running = OK(xrBeginSession(x->session, &begin));
        if (!x->running) x->lost = 1;
        x->last_time = 0;
      } else if (x->state == XR_SESSION_STATE_STOPPING) {
        x->running = 0;
        OK(xrEndSession(x->session));
      } else if (x->state == XR_SESSION_STATE_EXITING) {
        x->done = 1;
      } else if (x->state == XR_SESSION_STATE_LOSS_PENDING) {
        x->lost = 1;
      }
    }
  }
}

static void drop(struct Xr* x, JNIEnv* env) {
  if (atomic_fetch_sub(&x->holds, 1) != 1) return;
  (*env)->DeleteGlobalRef(env, x->activity);
  (*env)->DeleteGlobalRef(env, x->presenter);
  if (x->page) munmap(x->page, kHeadsetSize);
  free(x);
}

static int64_t now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static void* xr_main(void* arg) {
  // A process has one session at a time: a new one waits for the last one's end.
  static pthread_mutex_t only = PTHREAD_MUTEX_INITIALIZER;
  struct Xr* x = arg;
  pthread_setname_np(pthread_self(), "xr");
  if ((*x->vm)->AttachCurrentThread(x->vm, &x->env, NULL) != JNI_OK) return NULL;
  pthread_mutex_lock(&only);
  enum Ended ended = atomic_load(&x->stop) ? kEndedLeft : instance_start(x);
  if (ended == kEndedLeft && !atomic_load(&x->stop)) {
    if (session_start(x)) {
      tell_state(x);
      box_set_open(1);
      int64_t asked = 0;
      while (!x->done && !x->lost) {
        poll_events(x);
        if (x->done || x->lost) break;
        if (atomic_load(&x->stop)) {
          // Leaves by the runtime's states where it goes along, which fades rather than cuts.
          if (!asked) {
            asked = now_ms();
            if (!x->running || XR_FAILED(xrRequestExitSession(x->session))) break;
          } else if (now_ms() - asked > 2000) break;
        }
        if (x->running) frame(x);
        else usleep(20000);
      }
      if (x->lost) ended = kEndedFailed;
      box_set_open(0);
    } else ended = kEndedFailed;
  }
  session_stop(x);
  pthread_mutex_unlock(&only);
  LOGI("the headset session has ended (%d)", ended);
  (*x->env)->CallVoidMethod(x->env, x->presenter, x->on_ended, (jint)ended);
  java_check(x);
  JavaVM* vm = x->vm;
  drop(x, x->env);
  (*vm)->DetachCurrentThread(vm);
  return NULL;
}

// The page of the guest that runs, where that one was booted for a headset.
static struct HeadsetPage* page_open(const char* path) {
  const int fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) return NULL;
  struct stat st;
  void* p = MAP_FAILED;
  if (fstat(fd, &st) == 0 && st.st_size >= kHeadsetSize)
    p = mmap(NULL, kHeadsetSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (p == MAP_FAILED) return NULL;
  struct HeadsetPage* page = p;
  if (headset_page_stereo(page) && page->tangent[0] > 0 && page->tangent[1] > 0) return page;
  munmap(p, kHeadsetSize);
  return NULL;
}

JNIEXPORT jlong JNICALL Java_dev_idroid_panel_XrPresenter_start(JNIEnv* env, jobject self, jobject activity,
                                                                jintArray cells, jfloat bar_top, jint flags,
                                                                jfloat width, jstring page) {
  struct Xr* x = calloc(1, sizeof *x);
  if (!x) return 0;
  const jclass cls = (*env)->GetObjectClass(env, self);
  x->on_pointer = (*env)->GetMethodID(env, cls, "onPointer", "(IFFF)V");
  x->on_action = (*env)->GetMethodID(env, cls, "onAction", "(I)V");
  x->on_state = (*env)->GetMethodID(env, cls, "onState", "(IF)V");
  x->on_view = (*env)->GetMethodID(env, cls, "onView", "(FFF)V");
  x->on_ended = (*env)->GetMethodID(env, cls, "onEnded", "(I)V");
  x->draw_bar = (*env)->GetMethodID(env, cls, "drawBar", "(II)Landroid/graphics/Bitmap;");
  x->draw_wait = (*env)->GetMethodID(env, cls, "drawWait", "()Landroid/graphics/Bitmap;");
  const jsize n = (*env)->GetArrayLength(env, cells);
  if ((*env)->ExceptionCheck(env) || n < 1 || n > kMaxCells) {
    free(x);
    return 0;
  }
  (*env)->GetIntArrayRegion(env, cells, 0, n, x->cells);
  x->cell_count = n;
  x->bar_top = bar_top;
  x->flags = flags & (kStateCurved | kStateRoom);
  x->distance = 2;
  x->panel.width = clampf(width, kMinWidth, kMaxWidth);
  x->panel.height = x->panel.width * 9 / 16;
  x->panel.pose.q.w = x->head.q.w = x->origin.q.w = x->given.q.w = x->drawn_for.q.w = 1;
  const char* page_path = page ? (*env)->GetStringUTFChars(env, page, NULL) : NULL;
  if (page_path) {
    x->page = page_open(page_path);
    (*env)->ReleaseStringUTFChars(env, page, page_path);
  }
  LOGI("the guest draws %s", x->page ? "for the head, an eye in each half" : "one flat picture");
  input_init(&x->input, kActMove);
  (*env)->GetJavaVM(env, &x->vm);
  x->activity = (*env)->NewGlobalRef(env, activity);
  x->presenter = (*env)->NewGlobalRef(env, self);
  atomic_init(&x->holds, 2);
  pthread_t t;
  if (pthread_create(&t, NULL, xr_main, x) != 0) {
    atomic_store(&x->holds, 1);
    drop(x, env);
    return 0;
  }
  pthread_detach(t);
  return (jlong)(uintptr_t)x;
}

// Asks the session to end (onEnded says when it has) and gives the handle back.
JNIEXPORT void JNICALL Java_dev_idroid_panel_XrPresenter_stop(JNIEnv* env, jobject self, jlong handle) {
  (void)self;
  struct Xr* x = (struct Xr*)(uintptr_t)handle;
  atomic_store(&x->stop, 1);
  drop(x, env);
}
