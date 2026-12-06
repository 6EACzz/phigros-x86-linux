// AMediaFormat -- a real, working metadata dictionary.
//
// This is the one part of libmediandk that is genuinely useful in the port even
// though nothing decodes video: AMediaFormat is a name/type/value map that the game
// builds and passes around (Unity uses it in its video player and in the audio
// track enumeration path), and an implementation is cheap.  Making it work means a
// code path that only inspects formats behaves normally, and only the actual
// decode fails.
//
// Values are stored by type.  Strings and buffers are copied (the caller's memory
// is not retained, which is what the NDK contract promises); int32/int64/float/double
// are stored inline.  The map is a small array with linear lookup: a format holds a
// handful of keys, and a hash table would cost more than it saves.

#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <media/NdkMediaError.h>
#include <media/NdkMediaFormat.h>

#include "phx_proxy_common.h"

enum format_type {
  FORMAT_NONE = 0,
  FORMAT_INT32,
  FORMAT_INT64,
  FORMAT_FLOAT,
  FORMAT_DOUBLE,
  FORMAT_STRING,
  FORMAT_BUFFER,
  FORMAT_RECT,
};

struct format_entry {
  char *name;
  enum format_type type;
  int32_t i32;
  int64_t i64;
  float f32;
  double f64;
  void *data;   // string bytes or buffer bytes, owned
  size_t size;  // buffer size
  int32_t rect[4];
};

struct AMediaFormat {
  struct format_entry *entries;
  size_t count;
  size_t capacity;
  char *string_cache;  // last toString() result
};

static void entry_free(struct format_entry *e) {
  free(e->name);
  free(e->data);
  memset(e, 0, sizeof(*e));
}

static void format_clear_entries(AMediaFormat *format) {
  for (size_t i = 0; i < format->count; ++i) entry_free(&format->entries[i]);
  format->count = 0;
}

static struct format_entry *format_slot(AMediaFormat *format, const char *name, int create) {
  if (!format || !name) return NULL;
  for (size_t i = 0; i < format->count; ++i) {
    if (strcmp(format->entries[i].name, name) == 0) return &format->entries[i];
  }
  if (!create) return NULL;
  if (format->count == format->capacity) {
    size_t capacity = format->capacity ? format->capacity * 2 : 8;
    struct format_entry *grown =
        (struct format_entry *)realloc(format->entries, capacity * sizeof(*grown));
    if (!grown) return NULL;
    format->entries = grown;
    format->capacity = capacity;
  }
  struct format_entry *slot = &format->entries[format->count++];
  memset(slot, 0, sizeof(*slot));
  size_t len = strlen(name) + 1;
  slot->name = (char *)malloc(len);
  if (!slot->name) {
    format->count--;
    return NULL;
  }
  memcpy(slot->name, name, len);
  return slot;
}

AMediaFormat *AMediaFormat_new(void) {
  return (AMediaFormat *)calloc(1, sizeof(AMediaFormat));
}

media_status_t AMediaFormat_delete(AMediaFormat *format) {
  if (!format) return AMEDIA_ERROR_INVALID_PARAMETER;
  format_clear_entries(format);
  free(format->entries);
  free(format->string_cache);
  free(format);
  return AMEDIA_OK;
}

void AMediaFormat_clear(AMediaFormat *format) {
  if (!format) return;
  format_clear_entries(format);
}

// API 29 shape: copies *from* into the caller-provided *to* (which must exist).
media_status_t AMediaFormat_copy(AMediaFormat *to, AMediaFormat *from) {
  if (!to || !from) return AMEDIA_ERROR_INVALID_PARAMETER;
  format_clear_entries(to);
  for (size_t i = 0; i < from->count; ++i) {
    const struct format_entry *src = &from->entries[i];
    switch (src->type) {
      case FORMAT_INT32: AMediaFormat_setInt32(to, src->name, src->i32); break;
      case FORMAT_INT64: AMediaFormat_setInt64(to, src->name, src->i64); break;
      case FORMAT_FLOAT: AMediaFormat_setFloat(to, src->name, src->f32); break;
      case FORMAT_DOUBLE: AMediaFormat_setDouble(to, src->name, src->f64); break;
      case FORMAT_STRING:
        AMediaFormat_setString(to, src->name, (const char *)src->data);
        break;
      case FORMAT_BUFFER:
        AMediaFormat_setBuffer(to, src->name, src->data, src->size);
        break;
      case FORMAT_RECT:
        AMediaFormat_setRect(to, src->name, src->rect[0], src->rect[1], src->rect[2],
                             src->rect[3]);
        break;
      default: break;
    }
  }
  return AMEDIA_OK;
}

// --- setters -----------------------------------------------------------------

void AMediaFormat_setInt32(AMediaFormat *format, const char *name, int32_t value) {
  struct format_entry *e = format_slot(format, name, 1);
  if (!e) return;
  free(e->data);
  e->data = NULL;
  e->size = 0;
  e->type = FORMAT_INT32;
  e->i32 = value;
}

void AMediaFormat_setInt64(AMediaFormat *format, const char *name, int64_t value) {
  struct format_entry *e = format_slot(format, name, 1);
  if (!e) return;
  free(e->data);
  e->data = NULL;
  e->size = 0;
  e->type = FORMAT_INT64;
  e->i64 = value;
}

void AMediaFormat_setFloat(AMediaFormat *format, const char *name, float value) {
  struct format_entry *e = format_slot(format, name, 1);
  if (!e) return;
  free(e->data);
  e->data = NULL;
  e->size = 0;
  e->type = FORMAT_FLOAT;
  e->f32 = value;
}

void AMediaFormat_setDouble(AMediaFormat *format, const char *name, double value) {
  struct format_entry *e = format_slot(format, name, 1);
  if (!e) return;
  free(e->data);
  e->data = NULL;
  e->size = 0;
  e->type = FORMAT_DOUBLE;
  e->f64 = value;
}

void AMediaFormat_setString(AMediaFormat *format, const char *name, const char *value) {
  struct format_entry *e = format_slot(format, name, 1);
  if (!e) return;
  free(e->data);
  e->data = NULL;
  e->size = 0;
  e->type = FORMAT_STRING;
  if (value) {
    size_t len = strlen(value) + 1;
    e->data = malloc(len);
    if (e->data) {
      memcpy(e->data, value, len);
      e->size = len;
    }
  }
}

void AMediaFormat_setBuffer(AMediaFormat *format, const char *name, const void *data, size_t size) {
  struct format_entry *e = format_slot(format, name, 1);
  if (!e) return;
  free(e->data);
  e->data = NULL;
  e->size = 0;
  e->type = FORMAT_BUFFER;
  if (data && size) {
    e->data = malloc(size);
    if (e->data) {
      memcpy(e->data, data, size);
      e->size = size;
    }
  }
}

void AMediaFormat_setRect(AMediaFormat *format, const char *name, int32_t left, int32_t top,
                          int32_t right, int32_t bottom) {
  struct format_entry *e = format_slot(format, name, 1);
  if (!e) return;
  free(e->data);
  e->data = NULL;
  e->size = 0;
  e->type = FORMAT_RECT;
  e->rect[0] = left;
  e->rect[1] = top;
  e->rect[2] = right;
  e->rect[3] = bottom;
}

// --- getters -----------------------------------------------------------------
// The contract is bool: true when the key exists and the value has the requested
// type.  A type mismatch is a plain false, not an error code.

bool AMediaFormat_getInt32(AMediaFormat *format, const char *name, int32_t *out) {
  struct format_entry *e = format_slot(format, name, 0);
  if (!e || e->type != FORMAT_INT32) return false;
  if (out) *out = e->i32;
  return true;
}

bool AMediaFormat_getInt64(AMediaFormat *format, const char *name, int64_t *out) {
  struct format_entry *e = format_slot(format, name, 0);
  if (!e || e->type != FORMAT_INT64) return false;
  if (out) *out = e->i64;
  return true;
}

bool AMediaFormat_getFloat(AMediaFormat *format, const char *name, float *out) {
  struct format_entry *e = format_slot(format, name, 0);
  if (!e || e->type != FORMAT_FLOAT) return false;
  if (out) *out = e->f32;
  return true;
}

bool AMediaFormat_getDouble(AMediaFormat *format, const char *name, double *out) {
  struct format_entry *e = format_slot(format, name, 0);
  if (!e || e->type != FORMAT_DOUBLE) return false;
  if (out) *out = e->f64;
  return true;
}

bool AMediaFormat_getString(AMediaFormat *format, const char *name, const char **out) {
  struct format_entry *e = format_slot(format, name, 0);
  if (!e || e->type != FORMAT_STRING) return false;
  if (out) *out = (const char *)e->data;
  return true;
}

bool AMediaFormat_getSize(AMediaFormat *format, const char *name, size_t *out) {
  struct format_entry *e = format_slot(format, name, 0);
  if (!e || e->type != FORMAT_BUFFER) return false;
  if (out) *out = e->size;
  return true;
}

bool AMediaFormat_getBuffer(AMediaFormat *format, const char *name, void **outData, size_t *outSize) {
  struct format_entry *e = format_slot(format, name, 0);
  if (!e || e->type != FORMAT_BUFFER) return false;
  if (outData) *outData = e->data;
  if (outSize) *outSize = e->size;
  return true;
}

bool AMediaFormat_getRect(AMediaFormat *format, const char *name, int32_t *left, int32_t *top,
                          int32_t *right, int32_t *bottom) {
  struct format_entry *e = format_slot(format, name, 0);
  if (!e || e->type != FORMAT_RECT) return false;
  if (left) *left = e->rect[0];
  if (top) *top = e->rect[1];
  if (right) *right = e->rect[2];
  if (bottom) *bottom = e->rect[3];
  return true;
}

// AMediaFormat_toString hands back a debugging dump owned by the format object (the
// caller must NOT free it -- the NDK contract differs from MediaFormat's Java side,
// and callers only log it).
const char *AMediaFormat_toString(AMediaFormat *format) {
  if (!format) return NULL;
  size_t capacity = 128;
  for (size_t i = 0; i < format->count; ++i) capacity += 64 + (format->entries[i].size);
  char *out = (char *)malloc(capacity);
  if (!out) return NULL;
  size_t used = 0;
  out[0] = '\0';
  for (size_t i = 0; i < format->count; ++i) {
    const struct format_entry *e = &format->entries[i];
    int n = 0;
    switch (e->type) {
      case FORMAT_INT32: n = snprintf(out + used, capacity - used, "%s(int32)=%d; ", e->name, e->i32); break;
      case FORMAT_INT64:
        n = snprintf(out + used, capacity - used, "%s(int64)=%lld; ", e->name,
                     (long long)e->i64);
        break;
      case FORMAT_FLOAT: n = snprintf(out + used, capacity - used, "%s(float)=%g; ", e->name, (double)e->f32); break;
      case FORMAT_DOUBLE: n = snprintf(out + used, capacity - used, "%s(double)=%g; ", e->name, e->f64); break;
      case FORMAT_STRING:
        n = snprintf(out + used, capacity - used, "%s(string)=%s; ", e->name,
                     e->data ? (const char *)e->data : "(null)");
        break;
      case FORMAT_BUFFER: n = snprintf(out + used, capacity - used, "%s(buffer)=%zu bytes; ", e->name, e->size); break;
      case FORMAT_RECT:
        n = snprintf(out + used, capacity - used, "%s(rect)=%d,%d,%d,%d; ", e->name, e->rect[0],
                     e->rect[1], e->rect[2], e->rect[3]);
        break;
      default: n = snprintf(out + used, capacity - used, "%s=null; ", e->name); break;
    }
    if (n < 0) break;
    used += (size_t)n;
    if (used >= capacity) break;
  }
  // The buffer is owned by the format object so repeated toString() calls do not
  // leak: freed on the next call and on delete.
  free(format->string_cache);
  format->string_cache = out;
  return out;
}
