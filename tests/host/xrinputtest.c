// SPDX-License-Identifier: GPL-3.0-or-later
//
// The headset presenter's geometry and gestures (app/jni/xr_input.h). Runs on any computer:
// cc -std=gnu11 -Wall -Wextra -fsanitize=address,undefined tests/host/xrinputtest.c -lm -o xrinputtest && ./xrinputtest
#undef NDEBUG
#include "../../app/jni/xr_input.h"
#include <assert.h>
#include <stdio.h>

static const float kDt = 1.0f / 72, kAspect = 16.0f / 9;
enum { kHome = 1, kMove = 2 };

static void near_(float a, float b, float by) {
  if (fabsf(a - b) > by) printf("%f is not %f\n", a, b);
  assert(fabsf(a - b) <= by);
}
static struct Hand on(enum Target t, float u, float v) {
  return (struct Hand){.active = 1, .target = t, .u = u, .v = v};
}
static Vec3 unit(Vec3 v) { return v3_mul(v, 1 / v3_len(v)); }

// The point of the surface that (u, v) is, by the definitions of OpenXR's quad and cylinder.
static Vec3 point(const struct Surface* s, float u, float v) {
  const float y = (0.5f - v) * s->height;
  if (!s->radius) return pose_out(s->pose, v3((u - 0.5f) * s->width, y, 0));
  const float a = (u - 0.5f) * s->width / s->radius;
  return pose_out(s->pose, v3(s->radius * sinf(a), y, s->radius - s->radius * cosf(a)));
}

static void geometry(void) {
  const Vec3 eye = v3(0.3f, 1.6f, -0.2f);
  for (int bent = 0; bent < 2; ++bent)
    for (int yaw = 0; yaw < 8; ++yaw) {
      struct Surface s = {.width = 2.4f, .height = 1.35f};
      s.pose.p = v3_add(eye, v3(2 * sinf(yaw * 0.7f), 0.5f - yaw * 0.1f, 2 * cosf(yaw * 0.7f)));
      s.pose.q = face(s.pose.p, eye);
      if (bent) s.radius = bend_radius(s.width, 2);
      for (float u = -0.1f; u < 1.15f; u += 0.15f)
        for (float v = -0.1f; v < 1.15f; v += 0.15f) {
          const Vec3 to = v3_sub(point(&s, u, v), eye);
          float hu, hv, t;
          const int hit = surface_hit(&s, eye, unit(to), &hu, &hv, &t);
          assert(hit == (u >= 0 && u <= 1 && v >= 0 && v <= 1));
          near_(hu, u, 1e-3f), near_(hv, v, 1e-3f), near_(t, v3_len(to), 2e-3f);
        }
      float u, v, t;
      const Vec3 away = unit(v3_sub(eye, s.pose.p));
      if (!bent) assert(surface_hit(&s, eye, away, &u, &v, &t) == -1);
      else assert(surface_hit(&s, eye, away, &u, &v, &t) != 1);
      // Upright: the picture's x axis is level.
      near_(q_rot(s.pose.q, v3(1, 0, 0)).y, 0, 1e-5f);
    }
  // Ahead stays level, also of a head bent to the floor or back to the ceiling.
  for (int p = -3; p <= 3; ++p) {
    const float a = p * 0.5f;
    const Vec3 at = ahead((Pose){{sinf(a / 2), 0, 0, cosf(a / 2)}, {0, 1.5f, 0}}, 2);
    near_(at.x, 0, 1e-4f), near_(at.y, 1.5f, 1e-4f), near_(at.z, -2, 1e-3f);
  }
}

static struct Input in;
static struct Event ev[kMaxEvents];
static int step(struct Hand l, struct Hand r) {
  struct Hand h[2] = {l, r};
  const int n = input_step(&in, h, kDt, kAspect, ev);
  assert(n <= kMaxEvents);
  return n;
}
static const struct Hand gone;

static void clicks(void) {
  input_init(&in, kMove);
  struct Hand r = on(kScreen, 0.5f, 0.5f);
  assert(step(gone, r) == 1 && ev[0].kind == kEventHover);
  assert(step(gone, r) == 0);  // still: nothing to say
  r.select = 0.6f;
  assert(step(gone, r) == 0);
  r.select = 1;
  assert(step(gone, r) == 1 && ev[0].kind == kEventDown && ev[0].u == 0.5f);
  r.select = 0.5f;  // not let go yet
  assert(step(gone, r) == 0);
  r.select = 0.1f;
  assert(step(gone, r) == 1 && ev[0].kind == kEventUp);
  // Pressing beside the screen does nothing, and sliding on while pressed is no press.
  r = on(kScreen, 1.2f, 0.5f), r.select = 1;
  assert(step(gone, r) == 0);
  for (int i = 0; i < 60; ++i) {
    r.u = 0.5f;
    for (int k = 0, n = step(gone, r); k < n; ++k) assert(ev[k].kind == kEventHover);
  }
}

static void drags(void) {
  input_init(&in, kMove);
  struct Hand r = on(kScreen, 0.3f, 0.3f);
  step(gone, r);
  r.select = 1;
  assert(step(gone, r) == 1 && ev[0].kind == kEventDown);
  float last = 0.3f, biggest = 0;
  for (int i = 0; i < 90; ++i) {
    r.v = 0.3f + 0.005f * (i < 60 ? i : 60);
    for (int k = 0, n = step(gone, r); k < n; ++k) {
      assert(ev[k].kind == kEventMove && ev[k].v >= last);
      if (ev[k].v - last > biggest) biggest = ev[k].v - last;
      last = ev[k].v;
    }
  }
  assert(biggest < 0.015f);  // no jump where the slop ends
  near_(last, 0.6f, 0.03f);
  // Out over the edge: held to the screen, and let go there.
  r.v = 1.6f;
  for (int i = 0; i < 60; ++i) step(gone, r);
  near_(in.last_v, 1, 1e-6f);
  r.select = 0;
  assert(step(gone, r) == 1 && ev[0].kind == kEventUp && ev[0].v == 1);
}

static void pinches(void) {
  // The aim drops as the fingers close: the press is where it pointed before.
  input_init(&in, kMove);
  struct Hand r = on(kScreen, 0.5f, 0.5f);
  r.bare = 1;
  for (int i = 0; i < 40; ++i) step(gone, r);
  for (int i = 1; i <= 4; ++i) r.v = 0.5f + 0.01f * i, r.select = 0.17f * i, step(gone, r);
  r.select = 1;
  const int n = step(gone, r);
  assert(n == 1 && ev[0].kind == kEventDown);
  near_(ev[0].v, 0.5f, 0.003f);
  // A few untracked frames are no release. More of them are.
  for (int i = 0; i < 10; ++i) assert(step(gone, gone) == 0);
  assert(in.owner == 1);
  assert(step(gone, r) == 0 && in.owner == 1);
  int cancels = 0;
  for (int i = 0; i < 40; ++i)
    for (int k = 0, m = step(gone, gone); k < m; ++k) cancels += ev[k].kind == kEventCancel;
  assert(cancels == 1 && in.owner == -1);
}

static void two_hands(void) {
  input_init(&in, kMove);
  struct Hand l = on(kScreen, 0.2f, 0.2f), r = on(kScreen, 0.8f, 0.8f);
  assert(step(l, r) == 1 && ev[0].hand == 1);  // the right one points first
  l.select = 1;
  assert(step(l, r) == 1 && ev[0].kind == kEventDown && ev[0].hand == 0);
  r.select = 1;  // the screen takes one press at a time
  assert(step(l, r) == 0);
  l.select = 0;
  assert(step(l, r) >= 1 && ev[0].kind == kEventUp && ev[0].hand == 0);
  assert(in.owner == -1 && in.primary == 0);  // and the other's, held since, is no new one
  // With its hand gone the other one points.
  r.select = 0;
  assert(step(gone, r) == 1 && ev[0].kind == kEventHover && ev[0].hand == 1);
}

static void bar(void) {
  input_init(&in, kMove);
  struct Hand r = on(kBar, 0.1f, 0.5f);
  r.action = kHome, r.select = 1;
  assert(step(gone, r) == 0);
  r.select = 0;
  assert(step(gone, r) == 1 && ev[0].kind == kEventAction && ev[0].action == kHome);
  // Slid off before letting go: changed one's mind.
  r.select = 1, step(gone, r);
  r.action = 0, r.select = 0;
  assert(step(gone, r) == 0);
  // The handle moves the panel for as long as it is held, wherever the ray goes.
  r.action = kMove, r.select = 1;
  assert(step(gone, r) == 1 && ev[0].kind == kEventGrab);
  r.target = kNothing;
  assert(step(gone, r) == 0);
  r.select = 0;
  assert(step(gone, r) == 1 && ev[0].kind == kEventDrop);
  // So does the grip, on the screen.
  r = on(kScreen, 0.5f, 0.5f), r.grip = 1;
  assert(step(gone, r) == 1 && ev[0].kind == kEventGrab);
  r.select = 1;
  assert(step(gone, r) == 0);
  r.grip = 0;
  assert(step(gone, r) >= 1 && ev[0].kind == kEventDrop);
}

static void sticks(void) {
  input_init(&in, kMove);
  struct Hand r = on(kScreen, 0.5f, 0.5f);
  float turned = 0;
  r.stick = 0.2f;  // a resting stick
  for (int i = 0; i < 72; ++i) for (int k = 0, n = step(gone, r); k < n; ++k) assert(ev[k].kind != kEventWheel);
  r.stick = -1;
  for (int i = 0; i < 72; ++i)
    for (int k = 0, n = step(gone, r); k < n; ++k) if (ev[k].kind == kEventWheel) turned += ev[k].turn;
  assert(turned <= -6 && turned >= -7);
}

static void cancelled(void) {
  input_init(&in, kMove);
  struct Hand r = on(kScreen, 0.5f, 0.5f);
  r.select = 1;
  step(gone, r);
  assert(in.owner == 1);
  assert(input_cancel(&in, ev) == 1 && ev[0].kind == kEventCancel);
  assert(input_cancel(&in, ev) == 0);
  for (int k = 0, n = step(gone, r); k < n; ++k) assert(ev[k].kind == kEventHover);  // held since before
  r.select = 0, step(gone, r);
  r.select = 1;
  assert(step(gone, r) == 1 && ev[0].kind == kEventDown);
}

// The guest's world: where it begins, a pose through a matrix and back, and a ray's place on it.
static void immersive(void) {
  const float tangent[2] = {1.25f, 1.1f};
  for (int k = 0; k < 64; ++k) {
    Quat q = {sinf(k * 1.3f), cosf(k * 2.1f), sinf(k * 0.7f + 1), k % 8 ? cosf(k * 1.9f) : 0};
    const float len = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    q = (Quat){q.x / len, q.y / len, q.z / len, q.w / len};
    const Pose p = {q, v3(k * 0.1f, 1, -k * 0.2f)};
    const Vec3 c[3] = {q_rot(q, v3(1, 0, 0)), q_rot(q, v3(0, 1, 0)), q_rot(q, v3(0, 0, 1))};
    float m[16] = {c[0].x, c[0].y, c[0].z, 0, c[1].x, c[1].y, c[1].z, 0, c[2].x, c[2].y, c[2].z, 0, p.p.x, p.p.y, p.p.z, 1};
    Pose back;
    assert(pose_of_matrix(m, &back));
    near_(fabsf(q.x * back.q.x + q.y * back.q.y + q.z * back.q.z + q.w * back.q.w), 1, 1e-5f);
    near_(v3_len(v3_sub(p.p, back.p)), 0, 1e-6f);
    // A pose times its inverse is none, and the product is one after the other.
    const Vec3 v = v3(0.3f, -2, 1);
    near_(v3_len(v3_sub(pose_out(pose_mul(p, pose_inv(p)), v), v)), 0, 2e-5f);
    near_(v3_len(v3_sub(pose_out(pose_mul(p, back), v), pose_out(p, pose_out(back, v)))), 0, 2e-5f);
    near_(v3_len(v3_sub(pose_out(pose_inv(p), v), pose_in(p, v))), 0, 2e-5f);
    // Along the eyes' axis is the middle; by the tangents, the corners.
    float u, t;
    assert(aim_uv(p, p.p, q_rot(q, v3(0, 0, -1)), tangent, &u, &t));
    near_(u, 0.5f, 1e-5f), near_(t, 0.5f, 1e-5f);
    assert(aim_uv(p, p.p, q_rot(q, unit(v3(tangent[0], tangent[1], -1))), tangent, &u, &t));
    near_(u, 1, 1e-4f), near_(t, 0, 1e-4f);
    assert(!aim_uv(p, p.p, q_rot(q, v3(0, 0, 1)), tangent, &u, &t));
    // A hand beside the head that points at what is straight ahead there.
    const Vec3 hand = v3(0.3f, -0.4f, -0.3f);
    const Vec3 to = v3(0, 0, -0.3f - sqrtf(kAimDepth * kAimDepth - 0.25f));
    assert(aim_uv(p, pose_out(p, hand), q_rot(q, unit(v3_sub(to, hand))), tangent, &u, &t));
    near_(u, 0.5f, 1e-4f), near_(t, 0.5f, 1e-4f);
    // The world begins upright and ahead, at the head, and turning it leaves no roll.
    const Pose o = guest_origin(p);
    near_(v3_len(v3_sub(o.p, p.p)), 0, 1e-6f);
    near_(q_rot(o.q, v3(0, 1, 0)).y, 1, 1e-5f);
  }
  Pose out = {{9, 9, 9, 9}, {9, 9, 9}};
  float bad[16] = {0};
  assert(!pose_of_matrix(bad, &out));
  const float mirrored[16] = {-1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  assert(!pose_of_matrix(mirrored, &out));
  memcpy(bad, mirrored, sizeof bad), bad[0] = 1, bad[12] = NAN;
  assert(!pose_of_matrix(bad, &out) && out.q.w == 9);
  const Pose turned = guest_origin((Pose){{0, sinf(0.5f), 0, cosf(0.5f)}, {1, 2, 3}});
  near_(turned.q.y, sinf(0.5f), 1e-5f), near_(turned.q.w, cosf(0.5f), 1e-5f);
}

int main(void) {
  geometry();
  immersive();
  clicks();
  drags();
  pinches();
  two_hands();
  bar();
  sticks();
  cancelled();
  puts("xrinputtest: passed");
  return 0;
}
