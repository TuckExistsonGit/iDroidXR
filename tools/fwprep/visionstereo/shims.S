// SPDX-License-Identifier: GPL-3.0-or-later

// What fwprep adds to visionOS 27.2.1 (24N124) so that it follows the headset's head and draws
// each eye's own picture. Written for iDroid; nothing here is the firmware's. Each piece runs in
// unused zero bytes of the image it is for, entered from one replaced instruction, which it does
// first (or instead). All of them look at the headset page (kernel/headset_page.h), which is
// zero unless the app booted visionOS for a headset: then each does just what the instruction it
// replaced did, and the picture is the single flat one.
//
// tools/gen_vision_stereo.py assembles this and writes ../visionstereo.go. Code reaches
// nothing but the page and its own labels, so it runs wherever it lies. A piece that has to
// branch back into the firmware ends in a `b .`, which the generator points at its target.

#define kStereo 0x08
#define kEyeX 0x10
#define kTangents 0x18
#define kPoseCount 0x20
#define kLayerValid 0x40
#define kLayerPose 0x80
#define kPoses 0x100

.macro page reg
  movz \reg, #0x8000
  movk \reg, #0xffff, lsl #16
  movk \reg, #0xf, lsl #32
.endm

.text

// --- wakeboardd -----------------------------------------------------------------------------
// x16 and x17 are free at each of these sites, and the link register is saved by the function
// they are in.

// `cset w1, eq`: whether the headset is a mono one, as the layers' capabilities say it.
.globl wb_is_mono
wb_is_mono:
  cset w1, eq
  page x16
  ldr w16, [x16, #kStereo]
  cbz w16, 1f
  mov w1, #0
1:
  ret

// `ldur x1, [x8, #0xa4]`: a view's width and height. The panel holds two side by side.
.globl wb_view_size
wb_view_size:
  ldur x1, [x8, #0xa4]
  page x16
  ldr w16, [x16, #kStereo]
  cbz w16, 1f
  lsr w16, w1, #1
  bfi x1, x16, #0, #32
1:
  ret

// `fdiv s1, s0, s8`: the half-angles' tangents, across in s0 and upright in s1.
.globl wb_tangents
wb_tangents:
  fdiv s1, s0, s8
  page x16
  ldr w17, [x16, #kStereo]
  cbz w17, 1f
  ldp s0, s1, [x16, #kTangents]
1:
  ret

// `mov w2, #1`: how many views a frame has.
.globl wb_view_count
wb_view_count:
  mov w2, #1
  page x16
  ldr w16, [x16, #kStereo]
  cbz w16, 1f
  mov w2, #2
1:
  ret

// `mov x2, #0`, with the displays' calibration at sp: each eye's place across the head, the
// first of the last column of its eye-to-device matrix, and of the alternate one.
.globl wb_eyes
wb_eyes:
  mov x2, #0
  page x16
  ldr w17, [x16, #kStereo]
  cbz w17, 1f
  ldp w16, w17, [x16, #kEyeX]
  str w16, [sp, #0x150]
  str w17, [sp, #0x190]
  str w16, [sp, #0x370]
  str w17, [sp, #0x3b0]
1:
  ret

// `mov x3, x22`, just before the frame is composited, with its descriptor in x20. A layer drawn
// for one eye (the start's) is given to both, and the pose of the layer seen is published, which
// ikernel keeps with the swap this same thread submits next.
.globl wb_compose
wb_compose:
  mov x3, x22
  page x16
  ldr w17, [x16, #kStereo]
  cbz w17, 4f
  mov w4, #0x1610
  mov w5, #5
1:
  add x6, x20, x4
  ldr x7, [x6, #(0x1c0 + 0x150)]
  cbnz x7, 2f
  ldr x7, [x6, #0x1c0]
  str x7, [x6, #(0x1c0 + 0x150)]
2:
  add x4, x4, #0x4a0
  subs w5, w5, #1
  b.ne 1b
  mov w4, #0x1610
  ldrb w6, [x20, #0x80]
  cbnz w6, 3f
  mov w4, #0x1ab0
  ldrb w6, [x20, #0x81]
  cbnz w6, 3f
  str wzr, [x16, #kLayerValid]
  b 4f
3:
  add x4, x20, x4
  ldp x6, x7, [x4, #0x90]
  stp x6, x7, [x16, #kLayerPose]
  ldp x6, x7, [x4, #0xa0]
  stp x6, x7, [x16, #(kLayerPose + 0x10)]
  ldp x6, x7, [x4, #0xb0]
  stp x6, x7, [x16, #(kLayerPose + 0x20)]
  ldp x6, x7, [x4, #0xc0]
  stp x6, x7, [x16, #(kLayerPose + 0x30)]
  mov w6, #1
  str w6, [x16, #kLayerValid]
4:
  ret

// --- RealitySimulation ----------------------------------------------------------------------

// In -[RSSimulatedHeadset getPose:atTime:updateInternalState:], where it takes the pose it was
// given: the headset's newest instead, where there is one. x8 and x9 are free, and x2 is set
// before the place it returns to.
.globl rs_pose
rs_pose:
  page x8
  add x9, x8, #kPoseCount
  ldar w9, [x9]
  cbz w9, 1f
  and w9, w9, #15
  add x8, x8, #kPoses
  add x2, x8, x9, lsl #5
.globl rs_pose_to_given
rs_pose_to_given:
  b .
.globl rs_pose_to_own
rs_pose_to_own:
1:
  nop           // the replaced adrp, for this address
  b .

// --- ARKit ----------------------------------------------------------------------------------

// _ARCPredictorGetPoseWithOutputs, as query_device_anchor calls it: the pose apps that draw
// with Metal ask for. x1 is the matrix to fill, columns first; 0 says it was.
.globl ar_pose
ar_pose:
  page x16
  add x17, x16, #kPoseCount
  ldar w17, [x17]
  cbnz w17, 1f
.globl ar_pose_to_own
ar_pose_to_own:
  b .
1:
  and w17, w17, #15
  add x16, x16, #kPoses
  add x16, x16, x17, lsl #5
  ldr q5, [x16]              // the place
  ldp s0, s1, [x16, #0x10]   // x, y
  ldp s2, s3, [x16, #0x18]   // z, w
  fadd s16, s0, s0           // 2x, 2y, 2z
  fadd s17, s1, s1
  fadd s18, s2, s2
  fmul s19, s0, s16          // xx, yy, zz
  fmul s20, s1, s17
  fmul s21, s2, s18
  fmul s22, s0, s17          // xy, xz, yz
  fmul s23, s0, s18
  fmul s24, s1, s18
  fmul s25, s3, s16          // wx, wy, wz
  fmul s26, s3, s17
  fmul s27, s3, s18
  fmov s4, #1.0
  movi d28, #0
  fsub s6, s4, s20           // 1 - yy - zz, xy + wz, xz - wy
  fsub s6, s6, s21
  fadd s7, s22, s27
  stp s6, s7, [x1]
  fsub s6, s23, s26
  stp s6, s28, [x1, #8]
  fsub s6, s22, s27          // xy - wz, 1 - xx - zz, yz + wx
  fsub s7, s4, s19
  fsub s7, s7, s21
  stp s6, s7, [x1, #0x10]
  fadd s6, s24, s25
  stp s6, s28, [x1, #0x18]
  fadd s6, s23, s26          // xz + wy, yz - wx, 1 - xx - yy
  fsub s7, s24, s25
  stp s6, s7, [x1, #0x20]
  fsub s6, s4, s19
  fsub s6, s6, s20
  stp s6, s28, [x1, #0x28]
  str q5, [x1, #0x30]
  str s4, [x1, #0x3c]
  mov x0, #0
  ret
.globl ar_pose_end
ar_pose_end:
