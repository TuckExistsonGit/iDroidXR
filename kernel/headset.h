// SPDX-License-Identifier: GPL-3.0-or-later

// The headset page (headset_page.h) as ikernel keeps it: one shared mapping made before the
// guest starts, which every process inherits and maps into its guest anew at exec.
#pragma once
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "headset_page.h"
#include "identity.h"
#include "log.h"
#include "vm.h"

namespace idroid::headset {

inline const char* g_file = nullptr;  // --headset
// --headset-view: the eyes' distance in metres, and the tangents of half a picture's angles.
inline float g_eyes_apart = 0.063f, g_across = 1.2f, g_upright = 1.2f;
inline HeadsetPage* g_page = nullptr;

static_assert(IDROID_HEADSET_PAGE > vm::kCommpageRo && IDROID_HEADSET_PAGE + kHeadsetSize <= vm::kCommpage &&
              IDROID_HEADSET_PAGE >= vm::kCommpageRo + vm::kPage);

inline bool parse_view(const char* s) {
  float apart, across, upright;
  char end;
  if (sscanf(s, "%f:%f:%f%c", &apart, &across, &upright, &end) != 3) return false;
  if (!(apart >= 0.04f && apart <= 0.09f && across >= 0.5f && across <= 3 && upright >= 0.5f && upright <= 3))
    return false;
  g_eyes_apart = apart, g_across = across, g_upright = upright;
  return true;
}

// Once, before the guest's first process. Only visionOS has the page.
inline void start() {
  if (!identity::vision()) return;
  void* p = MAP_FAILED;
  if (g_file) {
    // The file itself is kept, never replaced: an app that waits for this boot has it mapped.
    const int fd = open(g_file, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0 && ftruncate(fd, kHeadsetSize) == 0)
      p = mmap(nullptr, kHeadsetSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) logf("ikernel: no headset page in %s (errno %d): one flat picture", g_file, errno);
    else headset_page_init(static_cast<HeadsetPage*>(p), g_eyes_apart, g_across, g_upright);
    if (fd >= 0) close(fd);
  }
  if (p == MAP_FAILED) p = mmap(nullptr, kHeadsetSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) fatal("headset page map failed");
  g_page = static_cast<HeadsetPage*>(p);
}

// At each exec, after the commpages. Only the compositor writes to it.
inline void install(const char* program) {
  if (!g_page) return;
  const char* name = strrchr(program, '/');
  const bool compositor = !strcmp(name ? name + 1 : program, "wakeboardd");
  void* const at = reinterpret_cast<void*>(IDROID_HEADSET_PAGE);
  // A length of 0 maps a shared mapping's pages a second time.
  if (mremap(g_page, 0, kHeadsetSize, MREMAP_MAYMOVE | MREMAP_FIXED, at) == MAP_FAILED ||
      mprotect(at, kHeadsetSize, compositor ? PROT_READ | PROT_WRITE : PROT_READ) != 0)
    fatal("headset page map failed");
  vm::mark(IDROID_HEADSET_PAGE, kHeadsetSize, true);
}

// As a display swap is submitted.
inline void swap(uint32_t id) {
  if (g_page && g_page->stereo) headset_page_swap(g_page, id);
}

}  // namespace idroid::headset
