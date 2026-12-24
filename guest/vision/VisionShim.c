// SPDX-License-Identifier: GPL-3.0-or-later
//
// Minimal visionOS guest shim loaded via DYLD_INSERT_LIBRARIES on RealityDevice roots.
// 1. Guards libxpc dictionary calls against OS_xpc_null (which otherwise traps backboardd
//    with signal 5 / "XPC API Misuse: Given object not of required type. Given: OS_xpc_null,
//    required: OS_xpc_dictionary"), logging the offending function and key to stderr.
// 2. Cleanly idles absent hardware daemons (polarisd, realitycamerad,
//    realitycoprocessorloaderd) instead of abort/crash-looping on Quest 3S.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xpc/xpc.h>

#ifdef __APPLE__
#define IDROID_INTERPOSE(_replacement, _replacee) \
  __attribute__((used)) static struct {           \
    const void* replacement;                      \
    const void* replacee;                         \
  } _idroid_interpose_##_replacee                 \
      __attribute__((section("__DATA,__interpose"))) = { \
          (const void*)(uintptr_t)&(_replacement),       \
          (const void*)(uintptr_t)&(_replacee),          \
  }
#else
#define IDROID_INTERPOSE(_replacement, _replacee)
#endif

static void log_str(const char* s) {
  if (!s) return;
  size_t len = strlen(s);
  if (len) (void)write(STDERR_FILENO, s, len);
}

static int g_null_logs = 0;

static void log_xpc_null(const char* fn, const char* key, xpc_object_t obj) {
  if (g_null_logs >= 64) return;
  ++g_null_logs;
  const char* prog = getprogname();
  log_str("idroid-vision: ");
  log_str(prog ? prog : "?");
  log_str(": ");
  log_str(fn);
  log_str(" got ");
  if (!obj) {
    log_str("NULL");
  } else if (xpc_get_type(obj) == XPC_TYPE_NULL) {
    log_str("OS_xpc_null");
  } else {
    log_str("non-dictionary");
  }
  if (key) {
    log_str(" key=");
    log_str(key);
  }
  log_str("\n");
}

static inline bool is_dict(xpc_object_t obj) {
  return obj != NULL && xpc_get_type(obj) == XPC_TYPE_DICTIONARY;
}

static xpc_object_t wrap_dict_get_value(xpc_object_t xdict, const char* key) {
  if (!is_dict(xdict)) {
    log_xpc_null("xpc_dictionary_get_value", key, xdict);
    return NULL;
  }
  return xpc_dictionary_get_value(xdict, key);
}
IDROID_INTERPOSE(wrap_dict_get_value, xpc_dictionary_get_value);

static void wrap_dict_set_value(xpc_object_t xdict, const char* key, xpc_object_t value) {
  if (!is_dict(xdict)) {
    log_xpc_null("xpc_dictionary_set_value", key, xdict);
    return;
  }
  xpc_dictionary_set_value(xdict, key, value);
}
IDROID_INTERPOSE(wrap_dict_set_value, xpc_dictionary_set_value);

static bool wrap_dict_get_bool(xpc_object_t xdict, const char* key) {
  if (!is_dict(xdict)) {
    log_xpc_null("xpc_dictionary_get_bool", key, xdict);
    return false;
  }
  return xpc_dictionary_get_bool(xdict, key);
}
IDROID_INTERPOSE(wrap_dict_get_bool, xpc_dictionary_get_bool);

static int64_t wrap_dict_get_int64(xpc_object_t xdict, const char* key) {
  if (!is_dict(xdict)) {
    log_xpc_null("xpc_dictionary_get_int64", key, xdict);
    return 0;
  }
  return xpc_dictionary_get_int64(xdict, key);
}
IDROID_INTERPOSE(wrap_dict_get_int64, xpc_dictionary_get_int64);

static uint64_t wrap_dict_get_uint64(xpc_object_t xdict, const char* key) {
  if (!is_dict(xdict)) {
    log_xpc_null("xpc_dictionary_get_uint64", key, xdict);
    return 0;
  }
  return xpc_dictionary_get_uint64(xdict, key);
}
IDROID_INTERPOSE(wrap_dict_get_uint64, xpc_dictionary_get_uint64);

static double wrap_dict_get_double(xpc_object_t xdict, const char* key) {
  if (!is_dict(xdict)) {
    log_xpc_null("xpc_dictionary_get_double", key, xdict);
    return 0.0;
  }
  return xpc_dictionary_get_double(xdict, key);
}
IDROID_INTERPOSE(wrap_dict_get_double, xpc_dictionary_get_double);

static const char* wrap_dict_get_string(xpc_object_t xdict, const char* key) {
  if (!is_dict(xdict)) {
    log_xpc_null("xpc_dictionary_get_string", key, xdict);
    return NULL;
  }
  return xpc_dictionary_get_string(xdict, key);
}
IDROID_INTERPOSE(wrap_dict_get_string, xpc_dictionary_get_string);

static const void* wrap_dict_get_data(xpc_object_t xdict, const char* key, size_t* length) {
  if (!is_dict(xdict)) {
    log_xpc_null("xpc_dictionary_get_data", key, xdict);
    if (length) *length = 0;
    return NULL;
  }
  return xpc_dictionary_get_data(xdict, key, length);
}
IDROID_INTERPOSE(wrap_dict_get_data, xpc_dictionary_get_data);

static size_t wrap_dict_get_count(xpc_object_t xdict) {
  if (!is_dict(xdict)) {
    log_xpc_null("xpc_dictionary_get_count", NULL, xdict);
    return 0;
  }
  return xpc_dictionary_get_count(xdict);
}
IDROID_INTERPOSE(wrap_dict_get_count, xpc_dictionary_get_count);

static xpc_object_t wrap_dict_get_dictionary(xpc_object_t xdict, const char* key) {
  if (!is_dict(xdict)) {
    log_xpc_null("xpc_dictionary_get_dictionary", key, xdict);
    return NULL;
  }
  return xpc_dictionary_get_dictionary(xdict, key);
}
IDROID_INTERPOSE(wrap_dict_get_dictionary, xpc_dictionary_get_dictionary);

static xpc_object_t wrap_dict_get_array(xpc_object_t xdict, const char* key) {
  if (!is_dict(xdict)) {
    log_xpc_null("xpc_dictionary_get_array", key, xdict);
    return NULL;
  }
  return xpc_dictionary_get_array(xdict, key);
}
IDROID_INTERPOSE(wrap_dict_get_array, xpc_dictionary_get_array);

static void wrap_dict_set_bool(xpc_object_t xdict, const char* key, bool value) {
  if (!is_dict(xdict)) {
    log_xpc_null("xpc_dictionary_set_bool", key, xdict);
    return;
  }
  xpc_dictionary_set_bool(xdict, key, value);
}
IDROID_INTERPOSE(wrap_dict_set_bool, xpc_dictionary_set_bool);

static void wrap_dict_set_int64(xpc_object_t xdict, const char* key, int64_t value) {
  if (!is_dict(xdict)) {
    log_xpc_null("xpc_dictionary_set_int64", key, xdict);
    return;
  }
  xpc_dictionary_set_int64(xdict, key, value);
}
IDROID_INTERPOSE(wrap_dict_set_int64, xpc_dictionary_set_int64);

static void wrap_dict_set_uint64(xpc_object_t xdict, const char* key, uint64_t value) {
  if (!is_dict(xdict)) {
    log_xpc_null("xpc_dictionary_set_uint64", key, xdict);
    return;
  }
  xpc_dictionary_set_uint64(xdict, key, value);
}
IDROID_INTERPOSE(wrap_dict_set_uint64, xpc_dictionary_set_uint64);

static void wrap_dict_set_double(xpc_object_t xdict, const char* key, double value) {
  if (!is_dict(xdict)) {
    log_xpc_null("xpc_dictionary_set_double", key, xdict);
    return;
  }
  xpc_dictionary_set_double(xdict, key, value);
}
IDROID_INTERPOSE(wrap_dict_set_double, xpc_dictionary_set_double);

static void wrap_dict_set_string(xpc_object_t xdict, const char* key, const char* value) {
  if (!is_dict(xdict)) {
    log_xpc_null("xpc_dictionary_set_string", key, xdict);
    return;
  }
  xpc_dictionary_set_string(xdict, key, value);
}
IDROID_INTERPOSE(wrap_dict_set_string, xpc_dictionary_set_string);

static bool wrap_dict_apply(xpc_object_t xdict, xpc_dictionary_applier_t applier) {
  if (!is_dict(xdict)) {
    log_xpc_null("xpc_dictionary_apply", NULL, xdict);
    return true;
  }
  return xpc_dictionary_apply(xdict, applier);
}
IDROID_INTERPOSE(wrap_dict_apply, xpc_dictionary_apply);

static xpc_object_t wrap_dict_create_reply(xpc_object_t original) {
  if (!is_dict(original)) {
    log_xpc_null("xpc_dictionary_create_reply", NULL, original);
    return NULL;
  }
  return xpc_dictionary_create_reply(original);
}
IDROID_INTERPOSE(wrap_dict_create_reply, xpc_dictionary_create_reply);

static xpc_connection_t wrap_dict_get_remote_connection(xpc_object_t xdict) {
  if (!is_dict(xdict)) {
    log_xpc_null("xpc_dictionary_get_remote_connection", NULL, xdict);
    return NULL;
  }
  return xpc_dictionary_get_remote_connection(xdict);
}
IDROID_INTERPOSE(wrap_dict_get_remote_connection, xpc_dictionary_get_remote_connection);

static xpc_object_t wrap_conn_send_sync(xpc_connection_t conn, xpc_object_t message) {
  if (!conn || !is_dict(message)) {
    log_xpc_null("xpc_connection_send_message_with_reply_sync", NULL, message);
    return xpc_dictionary_create(NULL, NULL, 0);
  }
  return xpc_connection_send_message_with_reply_sync(conn, message);
}
IDROID_INTERPOSE(wrap_conn_send_sync, xpc_connection_send_message_with_reply_sync);

static bool is_absent_hw_daemon(const char* prog) {
  if (!prog) return false;
  return strcmp(prog, "polarisd") == 0 ||
         strcmp(prog, "realitycamerad") == 0 ||
         strcmp(prog, "realitycoprocessorloaderd") == 0;
}

__attribute__((constructor)) static void idroid_vision_init(void) {
  const char* prog = getprogname();
  if (is_absent_hw_daemon(prog)) {
    log_str("idroid-vision: idling absent hardware daemon ");
    log_str(prog);
    log_str("\n");
    for (;;) pause();
  }
  log_str("idroid-vision: active in ");
  log_str(prog ? prog : "?");
  log_str("\n");
}
