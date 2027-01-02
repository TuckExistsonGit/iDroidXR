// SPDX-License-Identifier: GPL-3.0-or-later

// The headset page: what an Android headset and visionOS tell each other about the head, in
// memory that the app, ikernel and the guest share, as a pose is worth nothing once it has
// waited behind a socket. A file of the app's (`--headset`), which ikernel maps into every
// process of a visionOS guest at IDROID_HEADSET_PAGE. The code fwprep adds to the firmware
// (tools/fwprep/visionstereo/) reads it there. Without `--headset` the page is there too, all
// zero, and the firmware behaves as it would without that code.
//
// Who writes what:
//   ikernel, before the guest starts: magic, version, stereo, eye_x, tangent.
//   the app, each of the headset's frames: a pose, then pose_count.
//   wakeboardd, each of its frames: layer_pose, the pose the frame it is about to composite was
//     drawn for, and layer_valid.
//   ikernel, as wakeboardd submits that frame: layer_pose again, in swaps by the swap's id,
//     which the display link names the frame's buffer with ('IDSW', kernel/display_link.h).
//
// Poses are of the head in the guest's world: metres, x right, y up, -z ahead, as both OpenXR
// and ARKit have it. The guest's own head, without a headset, is at the origin and upright.
//
// Plain C, so the app's native side and ikernel both include it. The guest's programs are not
// trusted to keep it in order: a reader checks what it takes.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define IDROID_HEADSET_PAGE 0xFFFFF8000ull  // between the two commpages

enum {
  kHeadsetSize = 0x4000,
  kHeadsetMagic = 0x31475048,  // 'HPG1', of the file alone: on no link
  kHeadsetVersion = 1,
  kHeadsetPoses = 16,
  kHeadsetSwaps = 32,
};

struct HeadsetPose {
  float position[4];     // x, y, z, 0
  float orientation[4];  // x, y, z, w
};

struct HeadsetSwap {
  uint32_t swap;  // 0: being written, or none yet
  uint32_t pad[3];
  float pose[16];  // the head's place in the guest's world, columns first
};

struct HeadsetPage {
  uint32_t magic, version;
  uint32_t stereo;  // 1: the panel holds the left eye's picture and the right one's, side by side
  uint32_t pad0;
  float eye_x[2];    // each eye's place across the head, in metres
  float tangent[2];  // of half the angle each picture spans, across and upright
  uint32_t pose_count;  // how many poses were ever written; the newest is in (count & 15). 0: none
  uint32_t pad1[7];
  uint32_t layer_valid;
  uint32_t pad2[15];
  float layer_pose[16];
  uint8_t pad3[0x40];
  struct HeadsetPose poses[kHeadsetPoses];  // at 0x100
  uint8_t pad4[0x100];
  struct HeadsetSwap swaps[kHeadsetSwaps];  // at 0x400
};

// The guest's code has these offsets (tools/fwprep/visionstereo/shims.S).
#ifdef __cplusplus
#define IDROID_HEADSET_ASSERT static_assert
#else
#define IDROID_HEADSET_ASSERT _Static_assert
#endif
IDROID_HEADSET_ASSERT(offsetof(struct HeadsetPage, stereo) == 0x08, "stereo");
IDROID_HEADSET_ASSERT(offsetof(struct HeadsetPage, eye_x) == 0x10, "eye_x");
IDROID_HEADSET_ASSERT(offsetof(struct HeadsetPage, tangent) == 0x18, "tangent");
IDROID_HEADSET_ASSERT(offsetof(struct HeadsetPage, pose_count) == 0x20, "pose_count");
IDROID_HEADSET_ASSERT(offsetof(struct HeadsetPage, layer_valid) == 0x40, "layer_valid");
IDROID_HEADSET_ASSERT(offsetof(struct HeadsetPage, layer_pose) == 0x80, "layer_pose");
IDROID_HEADSET_ASSERT(offsetof(struct HeadsetPage, poses) == 0x100 && sizeof(struct HeadsetPose) == 32, "poses");
IDROID_HEADSET_ASSERT(offsetof(struct HeadsetPage, swaps) == 0x400, "swaps");
IDROID_HEADSET_ASSERT(sizeof(struct HeadsetPage) <= kHeadsetSize, "size");

// Begins a boot's page anew. An app that has the file mapped already goes on writing to it.
static inline void headset_page_init(struct HeadsetPage* page, float eyes_apart, float across, float upright) {
  memset(page, 0, sizeof *page);
  page->eye_x[0] = -eyes_apart / 2;
  page->eye_x[1] = eyes_apart / 2;
  page->tangent[0] = across;
  page->tangent[1] = upright;
  page->stereo = 1;
  page->version = kHeadsetVersion;
  __atomic_store_n(&page->magic, (uint32_t)kHeadsetMagic, __ATOMIC_RELEASE);
}

// The app's side: 1 if this is a page a boot made, whose picture has an eye in each half.
static inline int headset_page_stereo(const struct HeadsetPage* page) {
  return __atomic_load_n(&page->magic, __ATOMIC_ACQUIRE) == kHeadsetMagic && page->version == kHeadsetVersion &&
         page->stereo == 1;
}

// Gives the guest the head's newest pose. One writer.
static inline void headset_page_put_pose(struct HeadsetPage* page, const struct HeadsetPose* pose) {
  uint32_t n = __atomic_load_n(&page->pose_count, __ATOMIC_RELAXED) + 1;
  if (!n) n = kHeadsetPoses;  // around: 0 says there is none
  page->poses[n % kHeadsetPoses] = *pose;
  __atomic_store_n(&page->pose_count, n, __ATOMIC_RELEASE);
}

// ikernel's side, on the thread that submits the swap: keeps the pose its frame was drawn for.
static inline void headset_page_swap(struct HeadsetPage* page, uint32_t id) {
  if (!id || !__atomic_load_n(&page->layer_valid, __ATOMIC_ACQUIRE)) return;
  struct HeadsetSwap* s = &page->swaps[id % kHeadsetSwaps];
  __atomic_store_n(&s->swap, 0u, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_RELEASE);
  memcpy(s->pose, page->layer_pose, sizeof s->pose);
  __atomic_store_n(&s->swap, id, __ATOMIC_RELEASE);
}

// The pose of a swap's frame: 0 where the page no longer, or never, had it.
static inline int headset_page_find_swap(const struct HeadsetPage* page, uint32_t id, float pose[16]) {
  const struct HeadsetSwap* s = &page->swaps[id % kHeadsetSwaps];
  if (!id || __atomic_load_n(&s->swap, __ATOMIC_ACQUIRE) != id) return 0;
  memcpy(pose, s->pose, sizeof s->pose);
  __atomic_thread_fence(__ATOMIC_ACQUIRE);
  return __atomic_load_n(&s->swap, __ATOMIC_RELAXED) == id;
}
