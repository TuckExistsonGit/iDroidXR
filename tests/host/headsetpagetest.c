// SPDX-License-Identifier: GPL-3.0-or-later
//
// The headset page's rules (kernel/headset_page.h): a pose is read whole by its count, a swap's
// pose is that of its own frame and of no later one. Runs on any computer:
// cc -std=gnu11 -Wall -Wextra -pthread -fsanitize=address,undefined tests/host/headsetpagetest.c -o headsetpagetest && ./headsetpagetest
#undef NDEBUG
#include "../../kernel/headset_page.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>

static struct HeadsetPage g_page;
static int g_done;

static void* draws(void* arg) {
  (void)arg;
  for (uint32_t id = 1; id <= 200000; ++id) {
    for (int i = 0; i < 16; ++i) g_page.layer_pose[i] = (float)id;
    headset_page_swap(&g_page, id);
  }
  __atomic_store_n(&g_done, 1, __ATOMIC_RELEASE);
  return NULL;
}

int main(void) {
  struct HeadsetPage* p = &g_page;
  float m[16];
  assert(!headset_page_stereo(p));
  headset_page_init(p, 0.06f, 1.3f, 1.2f);
  assert(headset_page_stereo(p) && p->eye_x[0] == -0.03f && p->eye_x[1] == 0.03f && !p->pose_count);

  struct HeadsetPose pose = {{1, 2, 3, 0}, {0, 0, 0, 1}};
  headset_page_put_pose(p, &pose);
  assert(p->pose_count == 1 && p->poses[1].position[2] == 3 && !p->poses[0].orientation[3]);
  p->pose_count = UINT32_MAX;
  headset_page_put_pose(p, &pose);
  assert(p->pose_count && p->poses[p->pose_count % kHeadsetPoses].position[0] == 1);

  // No layer with a pose, no swap with one.
  headset_page_swap(p, 5);
  assert(!headset_page_find_swap(p, 5, m) && !headset_page_find_swap(p, 0, m));
  p->layer_valid = 1;
  p->layer_pose[12] = 7;
  headset_page_swap(p, 5);
  p->layer_pose[12] = 8;
  headset_page_swap(p, 6);
  assert(headset_page_find_swap(p, 5, m) && m[12] == 7);
  assert(headset_page_find_swap(p, 6, m) && m[12] == 8);
  headset_page_swap(p, 5 + kHeadsetSwaps);
  assert(!headset_page_find_swap(p, 5, m));

  // What is found while the guest draws on is one frame's throughout.
  pthread_t t;
  assert(pthread_create(&t, NULL, draws, NULL) == 0);
  while (!__atomic_load_n(&g_done, __ATOMIC_ACQUIRE))
    for (int k = 0; k < kHeadsetSwaps; ++k) {
      const uint32_t id = __atomic_load_n(&p->swaps[k].swap, __ATOMIC_ACQUIRE);
      if (!headset_page_find_swap(p, id, m)) continue;
      if (id <= 6 || id == 5 + kHeadsetSwaps) continue;
      for (int i = 0; i < 16; ++i) assert(m[i] == (float)id);
    }
  pthread_join(t, NULL);
  puts("headsetpagetest: passed");
  return 0;
}
