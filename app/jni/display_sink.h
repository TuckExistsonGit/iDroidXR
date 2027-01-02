// SPDX-License-Identifier: GPL-3.0-or-later

// Takes the display link's frames (display.c) somewhere other than SurfaceFlinger: the OpenXR
// presenter (xr.c) draws them into its own swapchain. One sink at a time, in the app's process.
#pragma once
#include <android/hardware_buffer.h>
#include <stdint.h>

struct DisplaySinkFrame {
  AHardwareBuffer* buffer;  // a reference the sink owns from here on
  uint64_t id;              // the host's name for the buffer, unique within a generation
  uint32_t width, height;
  int fence;            // acquire fence the sink owns (-1: ready)
  uint32_t generation;  // the host's connection; buffers of another one are stale
  uint32_t seq, flags;
  uint32_t swap;  // the guest's display swap it is the picture of (0: not known)
};

// Returns 1 if the sink took the frame, and then owes a display_sink_done for it. Called on
// the link's thread with no lock held.
typedef int (*DisplaySink)(const struct DisplaySinkFrame* frame);

// Sets or removes (NULL) the sink and has the host present its picture again.
__attribute__((visibility("default"))) void display_set_sink(DisplaySink sink);

// The frame's buffer may be drawn into again once `fence` signals (-1: now). Takes the fence
// and the buffer's reference. `shown`: the frame was put in front of the user.
__attribute__((visibility("default"))) void display_sink_done(const struct DisplaySinkFrame* frame,
                                                              int fence, int shown);
