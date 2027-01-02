// SPDX-License-Identifier: GPL-3.0-or-later

// The headset presenter's geometry and input, with no OpenXR, GL or Android in it, so that
// tests/host/xrinputtest.c runs it on any computer. Metres, radians and OpenXR's axes: x to the
// right, y up, z towards the viewer. A surface's picture is at z = 0 of its pose and faces +z.
#pragma once
#include <math.h>
#include <string.h>

typedef struct { float x, y, z; } Vec3;
typedef struct { float x, y, z, w; } Quat;
typedef struct { Quat q; Vec3 p; } Pose;

static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline Vec3 v3(float x, float y, float z) { return (Vec3){x, y, z}; }
static inline Vec3 v3_add(Vec3 a, Vec3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline Vec3 v3_sub(Vec3 a, Vec3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline Vec3 v3_mul(Vec3 a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
static inline float v3_dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline Vec3 v3_cross(Vec3 a, Vec3 b) {
  return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
static inline float v3_len(Vec3 a) { return sqrtf(v3_dot(a, a)); }
static inline Quat q_conj(Quat q) { return (Quat){-q.x, -q.y, -q.z, q.w}; }
static inline Quat q_mul(Quat a, Quat b) {
  return (Quat){a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
static inline Vec3 q_rot(Quat q, Vec3 v) {
  const Vec3 u = v3(q.x, q.y, q.z), t = v3_mul(v3_cross(u, v), 2);
  return v3_add(v3_add(v, v3_mul(t, q.w)), v3_cross(u, t));
}
static inline Vec3 pose_out(Pose p, Vec3 v) { return v3_add(p.p, q_rot(p.q, v)); }
static inline Vec3 pose_in(Pose p, Vec3 v) { return q_rot(q_conj(p.q), v3_sub(v, p.p)); }

static inline Pose pose_mul(Pose a, Pose b) { return (Pose){q_mul(a.q, b.q), pose_out(a, b.p)}; }
static inline Pose pose_inv(Pose p) { return (Pose){q_conj(p.q), pose_in(p, v3(0, 0, 0))}; }
// A pose as a matrix's four columns. 0 where it is no such matrix: not a rotation, or not finite.
static inline int pose_of_matrix(const float m[16], Pose* out) {
  for (int i = 0; i < 16; ++i)
    if (!isfinite(m[i]) || fabsf(m[i]) > 1e4f) return 0;
  const Vec3 x = v3(m[0], m[1], m[2]), y = v3(m[4], m[5], m[6]), z = v3(m[8], m[9], m[10]);
  if (fabsf(v3_len(x) - 1) > 0.01f || fabsf(v3_len(y) - 1) > 0.01f || v3_len(v3_sub(v3_cross(x, y), z)) > 0.02f ||
      fabsf(m[15] - 1) > 0.01f)
    return 0;
  // By the largest of the four, which is never near 0.
  const float w4 = 1 + x.x + y.y + z.z, x4 = 1 + x.x - y.y - z.z, y4 = 1 - x.x + y.y - z.z, z4 = 1 - x.x - y.y + z.z;
  Quat q;
  if (w4 >= x4 && w4 >= y4 && w4 >= z4) q = (Quat){y.z - z.y, z.x - x.z, x.y - y.x, w4};
  else if (x4 >= y4 && x4 >= z4) q = (Quat){x4, x.y + y.x, z.x + x.z, y.z - z.y};
  else if (y4 >= z4) q = (Quat){x.y + y.x, y4, y.z + z.y, z.x - x.z};
  else q = (Quat){z.x + x.z, y.z + z.y, z4, x.y - y.x};
  const float len = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
  *out = (Pose){{q.x / len, q.y / len, q.z / len, q.w / len}, {m[12], m[13], m[14]}};
  return 1;
}

// Upright, with +z turned towards `to`.
static inline Quat face(Vec3 from, Vec3 to) {
  const Vec3 d = v3_sub(to, from);
  const float len = v3_len(d);
  if (len < 1e-4f) return (Quat){0, 0, 0, 1};
  const float yaw = atan2f(d.x, d.z), pitch = -asinf(clampf(d.y / len, -1, 1));
  return q_mul((Quat){0, sinf(yaw / 2), 0, cosf(yaw / 2)}, (Quat){sinf(pitch / 2), 0, 0, cosf(pitch / 2)});
}

struct Surface {
  Pose pose;  // of the picture's centre
  float width, height;
  float radius;  // of the cylinder it is bent around (0: flat)
};

enum { kMinDistanceCm = 60, kMaxDistanceCm = 600 };
static const float kMinWidth = 0.8f, kMaxWidth = 6.0f;

// A screen's bend for its width and distance: about the viewer, but never past a third of a turn.
static inline float bend_radius(float width, float distance) { return fmaxf(distance, width / 2.0944f); }

// Where the ray from `at` along `dir` (unit) meets the surface: u and v from its top left, 0..1
// inside and beyond that outside. Returns whether it meets it inside, `*t` being how far along.
// -1: it meets not even its continuation.
static inline int surface_hit(const struct Surface* s, Vec3 at, Vec3 dir, float* u, float* v, float* t) {
  const Vec3 o = pose_in(s->pose, at), d = q_rot(q_conj(s->pose.q), dir);
  Vec3 hit;
  float far;
  if (s->radius > 0) {
    // The axis is parallel to y through (0, 0, radius). The farther root is the inner face.
    const float oz = o.z - s->radius, a = d.x * d.x + d.z * d.z, b = o.x * d.x + oz * d.z;
    const float c = o.x * o.x + oz * oz - s->radius * s->radius, disc = b * b - a * c;
    if (a < 1e-8f || disc < 0) return -1;
    far = (-b + sqrtf(disc)) / a;
    if (far <= 0) return -1;
    hit = v3_add(o, v3_mul(d, far));
    *u = 0.5f + atan2f(hit.x, s->radius - hit.z) * s->radius / s->width;
  } else {
    if (d.z > -1e-6f || o.z <= 0) return -1;
    far = -o.z / d.z;
    hit = v3_add(o, v3_mul(d, far));
    *u = 0.5f + hit.x / s->width;
  }
  *v = 0.5f - hit.y / s->height;
  *t = far;
  return *u >= 0 && *u <= 1 && *v >= 0 && *v <= 1;
}

// In front of the head at its height, whichever way it is tilted.
static inline Vec3 ahead(Pose head, float distance) {
  Vec3 f = q_rot(head.q, v3(0, 0, -1));
  if (f.x * f.x + f.z * f.z < 0.05f) {  // looking at the floor or the ceiling: the head's top says where
    f = v3_mul(q_rot(head.q, v3(0, 1, 0)), f.y < 0 ? 1 : -1);
  }
  f.y = 0;
  const float len = v3_len(f);
  f = len > 1e-4f ? v3_mul(f, distance / len) : v3(0, 0, -distance);
  return v3_add(head.p, f);
}

// ---- the guest's world, where visionOS draws for the head (kernel/headset_page.h) ----

// Where the guest's origin is in the room: at the head, upright, facing as it does.
static inline Pose guest_origin(Pose head) {
  return (Pose){face(ahead(head, 1), head.p), head.p};
}

// The guest takes a place on its picture, not a ray: it sends its own through there from the
// head. So the hand's ray is followed to where windows hang, and that point is seen from the head.
static const float kAimDepth = 1.5f;

// u and v of the point on a picture of these tangents, from its top left; beyond 0..1 outside it.
// 0 where the ray goes behind the head.
static inline int aim_uv(Pose head, Vec3 at, Vec3 dir, const float tangent[2], float* u, float* v) {
  const Vec3 p = pose_in(head, v3_add(at, v3_mul(dir, kAimDepth)));
  if (p.z > -0.1f) return 0;
  *u = 0.5f - 0.5f * p.x / p.z / tangent[0];
  *v = 0.5f + 0.5f * p.y / p.z / tangent[1];
  return 1;
}

// Casiez, Roussel and Vogel's "1 euro filter": steady when still, quick when moving.
struct OneEuro { float value, speed; int started; };
static inline float one_euro(struct OneEuro* f, float x, float dt, float still_hz, float gain) {
  if (!f->started || dt <= 0) {
    *f = (struct OneEuro){x, 0, 1};
    return x;
  }
  const float tau = 6.2831853f * dt;
  const float ds = tau / (tau + 1);  // the speed's own cutoff: 1 Hz
  f->speed += ds * ((x - f->value) / dt - f->speed);
  const float a = tau * (still_hz + gain * fabsf(f->speed));
  f->value += a / (a + 1) * (x - f->value);
  return f->value;
}

// ---- hands and controllers to what the guest and the presenter do ----

enum Target { kNothing, kScreen, kBar };
// The phases Java's VisionPointer knows, and a wheel's step.
enum EventKind { kEventDown, kEventMove, kEventUp, kEventCancel, kEventHover, kEventWheel,
                 kEventAction, kEventGrab, kEventDrop };
struct Event { enum EventKind kind; int hand, action; float u, v, turn; };

// One hand or controller, this frame.
struct Hand {
  int active;        // it is tracked and points somewhere
  int bare;          // a hand, not a controller
  enum Target target;
  float u, v;        // on the target; for the screen, also past its edges
  int action;        // the bar's cell (enum of the caller's; 0: none)
  float select;      // trigger or pinch, 0..1
  float grip;        // squeeze or fist, 0..1
  float stick;       // y, up positive
};

enum { kTrail = 24 };
struct HandState {
  int selecting, gripping;
  struct OneEuro u, v;
  enum Target target;
  struct { float u, v, age; } trail[kTrail];  // newest first
  int trailing;
};

struct Input {
  struct HandState hands[2];
  int primary;     // the hand that points: the last one that pressed
  int owner;       // the hand whose press is on the screen, or -1
  int bar_owner;   // the hand whose press is on the bar, or -1
  int bar_action;
  int grabber;     // the hand that moves the panel, or -1
  int grab_by_grip;
  int dragging;
  float from_u, from_v, off_u, off_v, last_u, last_v;
  float lost;      // seconds the owner has not been tracked
  float turned;    // the stick's, not yet a whole step
  int move_action; // the bar's cell that is the handle
};

static const float kPress = 0.7f, kRelease = 0.4f;
static const float kLostGrace = 0.25f;      // a hand blinks out of tracking for a few frames
static const float kPinchLookback = 0.07f;  // closing the fingers moves the aim before the pinch is seen
static const float kSlopBare = 0.02f, kSlop = 0.008f;  // of the screen's width, before a press is a drag

static inline void input_init(struct Input* in, int move_action) {
  memset(in, 0, sizeof *in);
  in->primary = 1;
  in->owner = in->bar_owner = in->grabber = -1;
  in->move_action = move_action;
}

// Ends whatever is going on: the session lost its focus, say. Returns how many events.
static inline int input_cancel(struct Input* in, struct Event* out) {
  int n = 0;
  if (in->owner >= 0) out[n++] = (struct Event){kEventCancel, in->owner, 0, in->last_u, in->last_v, 0};
  if (in->grabber >= 0) out[n++] = (struct Event){kEventDrop, in->grabber, 0, 0, 0, 0};
  const int move = in->move_action, primary = in->primary;
  input_init(in, move);
  in->primary = primary;
  // A trigger still held must be let go before it presses again.
  in->hands[0].selecting = in->hands[1].selecting = in->hands[0].gripping = in->hands[1].gripping = 1;
  return n;
}

enum { kMaxEvents = 8 };

// `hands` are this frame's raw ones; u and v on the screen come back smoothed. `aspect` is the
// screen's width over its height. Returns how many events are in `out` (kMaxEvents at most).
static inline int input_step(struct Input* in, struct Hand hands[2], float dt, float aspect, struct Event* out) {
  int n = 0, pressed[2], released[2], gripped[2], dropped[2];
  for (int i = 0; i < 2; ++i) {
    struct Hand* h = &hands[i];
    struct HandState* s = &in->hands[i];
    pressed[i] = released[i] = gripped[i] = dropped[i] = 0;
    if (!h->active) {
      s->trailing = 0;
      s->u.started = s->v.started = 0;
      continue;  // its buttons stay as they were: a blink is no release
    }
    if (h->target != s->target) {
      s->trailing = 0;
      s->u.started = s->v.started = 0;
      s->target = h->target;
    }
    if (h->target == kScreen) {
      h->u = one_euro(&s->u, h->u, dt, h->bare ? 1.5f : 5, 25);
      h->v = one_euro(&s->v, h->v, dt, h->bare ? 1.5f : 5, 25);
      if (s->trailing < kTrail) ++s->trailing;
      for (int k = s->trailing - 1; k > 0; --k) {
        s->trail[k] = s->trail[k - 1];
        s->trail[k].age += dt;
      }
      s->trail[0].u = h->u, s->trail[0].v = h->v, s->trail[0].age = 0;
    }
    if (!s->selecting && h->select >= kPress) s->selecting = pressed[i] = 1;
    else if (s->selecting && h->select <= kRelease) s->selecting = 0, released[i] = 1;
    if (!s->gripping && h->grip >= kPress) s->gripping = gripped[i] = 1;
    else if (s->gripping && h->grip <= kRelease) s->gripping = 0, dropped[i] = 1;
  }

  // The press in hand first, so that a release and another hand's press in one frame keep order.
  const int owner = in->owner;
  if (owner >= 0) {
    const struct Hand* h = &hands[owner];
    const int on_screen = h->active && h->target == kScreen;
    if (on_screen) {
      const float du = h->u - in->from_u, dv = (h->v - in->from_v) / aspect;
      const float slop = h->bare ? kSlopBare : kSlop;
      if (!in->dragging && du * du + dv * dv > slop * slop) {
        // From here the picture goes with the hand, with no jump over the slop.
        in->dragging = 1;
        in->off_u = in->from_u - h->u, in->off_v = in->from_v - h->v;
      }
      if (in->dragging && !released[owner]) {
        const float u = clampf(h->u + in->off_u, 0, 1), v = clampf(h->v + in->off_v, 0, 1);
        if (u != in->last_u || v != in->last_v)
          out[n++] = (struct Event){kEventMove, owner, 0, in->last_u = u, in->last_v = v, 0};
      }
    }
    in->lost = h->active ? 0 : in->lost + dt;
    if (released[owner]) {
      out[n++] = (struct Event){kEventUp, owner, 0, in->last_u, in->last_v, 0};
      in->owner = -1;
    } else if (in->lost > kLostGrace) {
      out[n++] = (struct Event){kEventCancel, owner, 0, in->last_u, in->last_v, 0};
      in->owner = -1;
    }
  }
  if (in->bar_owner >= 0) {
    const int i = in->bar_owner;
    if (released[i]) {
      if (hands[i].target == kBar && hands[i].action == in->bar_action)
        out[n++] = (struct Event){kEventAction, i, in->bar_action, 0, 0, 0};
      in->bar_owner = -1;
    } else if (!hands[i].active) in->bar_owner = -1;
  }
  if (in->grabber >= 0) {
    const int i = in->grabber;
    if (in->grab_by_grip ? dropped[i] : released[i]) {
      out[n++] = (struct Event){kEventDrop, i, 0, 0, 0, 0};
      in->grabber = -1;
    }
  }

  for (int i = 0; i < 2 && in->owner < 0 && in->bar_owner < 0 && in->grabber < 0; ++i) {
    struct Hand* h = &hands[i];
    if (!h->active || h->target == kNothing) continue;
    const int inside = h->target != kScreen || (h->u >= 0 && h->u <= 1 && h->v >= 0 && h->v <= 1);
    if (!inside) continue;
    const int handle = pressed[i] && h->target == kBar && h->action == in->move_action;
    if (gripped[i] || handle) {
      in->primary = in->grabber = i;
      in->grab_by_grip = !handle;
      out[n++] = (struct Event){kEventGrab, i, 0, 0, 0, 0};
    } else if (pressed[i] && h->target == kBar) {
      in->primary = i;
      if (h->action) in->bar_owner = i, in->bar_action = h->action;
    } else if (pressed[i]) {
      const struct HandState* s = &in->hands[i];
      float u = h->u, v = h->v;
      // Where it pointed before the fingers began to close.
      for (int k = 0; h->bare && k < s->trailing && s->trail[k].age <= kPinchLookback; ++k)
        u = s->trail[k].u, v = s->trail[k].v;
      u = clampf(u, 0, 1), v = clampf(v, 0, 1);
      in->primary = in->owner = i;
      in->dragging = 0;
      in->lost = 0;
      in->turned = 0;
      in->from_u = in->last_u = u, in->from_v = in->last_v = v;
      out[n++] = (struct Event){kEventDown, i, 0, u, v, 0};
    }
  }

  if (!hands[in->primary].active && hands[!in->primary].active && in->owner < 0 && in->bar_owner < 0 &&
      in->grabber < 0)
    in->primary = !in->primary;
  const struct Hand* h = &hands[in->primary];
  const int over = h->active && h->target == kScreen && h->u >= 0 && h->u <= 1 && h->v >= 0 && h->v <= 1;
  if (over && in->owner < 0 && in->bar_owner < 0 && in->grabber < 0 && n < kMaxEvents - 1) {
    if (fabsf(h->u - in->last_u) > 0.0004f || fabsf(h->v - in->last_v) > 0.0004f)
      out[n++] = (struct Event){kEventHover, in->primary, 0, in->last_u = h->u, in->last_v = h->v, 0};
    if (fabsf(h->stick) > 0.25f) in->turned += h->stick * 7 * dt;
    else in->turned = 0;
    if (fabsf(in->turned) >= 1) {
      const float step = in->turned > 0 ? 1 : -1;
      in->turned -= step;
      out[n++] = (struct Event){kEventWheel, in->primary, 0, h->u, h->v, step};
    }
  }
  return n;
}
