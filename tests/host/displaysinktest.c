// SPDX-License-Identifier: GPL-3.0-or-later
//
// The display link with a sink in the layer's place (app/jni/display_sink.h), as in a headset:
// frames reach it, each is acknowledged once and only when it is done with, and the host is told
// to present anew. A static Android program, which runs on plain Linux as well:
// x86_64-linux-android33-clang -O2 -static -Wl,--unresolved-symbols=ignore-all tests/host/displaysinktest.c -ldl -o displaysinktest
// (what is unresolved is SurfaceFlinger's, which nothing here calls).
#undef NDEBUG
#include "../../app/jni/display.c"
#include <assert.h>
#include <stdio.h>

// Stand-ins for the buffers, counted by their references.
struct AHardwareBuffer { atomic_int refs; };
static struct AHardwareBuffer g_fake = {1};
void AHardwareBuffer_acquire(AHardwareBuffer* b) { atomic_fetch_add(&b->refs, 1); }
void AHardwareBuffer_release(AHardwareBuffer* b) { assert(atomic_fetch_sub(&b->refs, 1) > 0); }
int AHardwareBuffer_recvHandleFromUnixSocket(int fd, AHardwareBuffer** out) {
  char c;
  assert(recv(fd, &c, 1, 0) == 1);
  *out = &g_fake;
  return 0;
}
int __android_log_print(int level, const char* tag, const char* format, ...) {
  (void)level, (void)tag, (void)format;
  return 0;
}

static struct DisplayPacket receive(int fd) {
  struct pollfd p = {fd, POLLIN, 0};
  assert(poll(&p, 1, 2000) == 1);
  struct DisplayPacket packet;
  assert(recv(fd, &packet, sizeof packet, 0) == sizeof packet);
  return packet;
}
static void none(int fd) {
  struct pollfd p = {fd, POLLIN, 0};
  assert(poll(&p, 1, 50) == 0);
}
static void send_packet(int fd, struct DisplayPacket p) { assert(send(fd, &p, sizeof p, 0) == sizeof p); }

static pthread_mutex_t g_got_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_got_changed = PTHREAD_COND_INITIALIZER;
static struct DisplaySinkFrame g_got;
static int g_got_count, g_refuse;
static int sink(const struct DisplaySinkFrame* f) {
  // display.c must not hold its lock here: the sink takes its own.
  assert(pthread_mutex_trylock(&g_lock) == 0);
  pthread_mutex_unlock(&g_lock);
  if (g_refuse) return 0;
  pthread_mutex_lock(&g_got_lock);
  g_got = *f;
  ++g_got_count;
  pthread_cond_signal(&g_got_changed);
  pthread_mutex_unlock(&g_got_lock);
  return 1;
}
static struct DisplaySinkFrame got(int count) {
  pthread_mutex_lock(&g_got_lock);
  while (g_got_count < count) pthread_cond_wait(&g_got_changed, &g_got_lock);
  struct DisplaySinkFrame f = g_got;
  pthread_mutex_unlock(&g_got_lock);
  return f;
}
static void* server(void* fd) {
  serve((int)(intptr_t)fd);
  return NULL;
}

int main(void) {
  int pair[2];
  assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) == 0);
  const int host = pair[1];
  pthread_t t;
  assert(pthread_create(&t, NULL, server, (void*)(intptr_t)pair[0]) == 0);
  struct DisplayPacket p = receive(host);
  assert(p.magic == kDisplayShowing && !p.a && (p.d & kDisplayShowingHidden));

  // A sink shows in the layer's place, at no given times.
  display_set_sink(sink);
  p = receive(host);
  assert(p.magic == kDisplayShowing && !p.a);
  p = receive(host);
  assert(p.magic == kDisplayShowing && p.a && p.b && p.c == kDisplayVersion);
  assert(!(p.d & (kDisplayShowingHidden | kDisplayPacesFrames)) && (p.d & kDisplayNamesSwaps));

  send_packet(host, (struct DisplayPacket){kDisplayBuffer, 7, 0, 1920, 1080});
  assert(send(host, "b", 1, 0) == 1);
  send_packet(host, (struct DisplayPacket){kDisplayFrame, 7, 0, 41, kDisplayReleaseFences});
  struct DisplaySinkFrame f = got(1);
  assert(f.buffer == &g_fake && f.id == 7 && f.width == 1920 && f.height == 1080 && f.seq == 41 && f.fence == -1);
  assert(atomic_load(&g_fake.refs) == 2);
  none(host);  // the sink has it still
  display_sink_done(&f, -1, 1);
  p = receive(host);
  assert(p.magic == kDisplayReleased && p.a == 41 && p.b == 0);
  assert(atomic_load(&g_fake.refs) == 1);

  // A host that asks when it was shown is told, with no time. Its swap comes ahead of it, and is
  // no other frame's.
  assert(f.swap == 0);
  send_packet(host, (struct DisplayPacket){kDisplayFrameSwap, 42, 9001, 0, 0});
  send_packet(host, (struct DisplayPacket){kDisplayFrame, 7, 0, 42, kDisplayReleaseFences | kDisplayGlassTime});
  f = got(2);
  assert(f.swap == 9001);
  display_sink_done(&f, -1, 1);
  int released = 0, glass = 0;
  for (int i = 0; i < 2; ++i) {
    p = receive(host);
    assert(p.a == 42);
    if (p.magic == kDisplayReleased) ++released;
    else if (p.magic == kDisplayOnGlass && !p.b && !p.c) ++glass;
  }
  assert(released == 1 && glass == 1);

  // One the sink will not have goes straight back.
  g_refuse = 1;
  send_packet(host, (struct DisplayPacket){kDisplayFrame, 7, 0, 43, kDisplayReleaseFences});
  p = receive(host);
  assert(p.magic == kDisplayReleased && p.a == 43 && atomic_load(&g_fake.refs) == 1);
  g_refuse = 0;

  // A frame that outlives its host is let go without a word to the next one.
  send_packet(host, (struct DisplayPacket){kDisplayFrame, 7, 0, 44, kDisplayReleaseFences});
  f = got(3);
  assert(f.swap == 0);
  display_set_sink(NULL);
  p = receive(host);
  assert(p.magic == kDisplayShowing && !p.a && (p.d & kDisplayShowingHidden));
  close(host);
  pthread_join(t, NULL);
  assert(atomic_load(&g_fake.refs) == 1);
  display_sink_done(&f, -1, 0);
  assert(atomic_load(&g_fake.refs) == 0);
  puts("displaysinktest: passed");
  return 0;
}
