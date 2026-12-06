// liblog.so -- the guest side of the Android logging API.
//
// bionic's liblog normally talks to the logd socket.  The port has no logd: the
// host log is reachable through the phx.log.write hostcall (docs/HOSTCALL_ABI.md,
// "log" group), so everything here formats into a stack buffer and forwards one
// line through that single hostcall.
//
// Which is also why this file must not link liblog -- it *is* liblog -- and why
// it does not go through the proxies' common header: that header logs through
// phx.log.write too, but liblog's own entry points have to keep the priority and
// tag prefix, so the formatting lives here.
//
// The exported symbol set matches the vendor library's .dynsym
// (guest/proxy/gen/exports/liblog_exports.txt, 64 symbols).  The pieces that only
// a log *reader* (logcat inside the guest) would need -- logger_list,
// event-tag map, the binary-log parser -- keep their ABI but report "no log",
// because there is no ring buffer to read back from inside the guest.

#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

#include <android/log.h>

#include "phx_guest_abi.h"

// ---------------------------------------------------------------------------
// Core: one hostcall per complete line.
// ---------------------------------------------------------------------------

// The host log knows about priorities, but the hostcall carries a single string,
// so the priority is rendered into the line ("I/Tag: text").  That keeps the host
// log readable without extending the ABI for one field.
static const char kPrioChar[] = "??VDIWEFS";

static void log_emit(int prio, const char *tag, const char *text) {
  char line[1200];
  const char p = (prio >= 0 && prio <= (int)(sizeof(kPrioChar) - 2)) ? kPrioChar[prio] : '?';
  // Truncate rather than overflow: a runaway printf argument must not turn a log
  // call into a crash inside the guest.
  snprintf(line, sizeof(line), "%c/%s: %s", p, (tag && *tag) ? tag : "?", (text && *text) ? text : "");
  phx_hc1(PHX_HC_LOG_WRITE, (uint64_t)(uintptr_t)line);
}

int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
  char text[1024];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(text, sizeof(text), fmt ? fmt : "", ap);
  va_end(ap);
  if (n < 0) return -1;
  log_emit(prio, tag, text);
  return n;
}

int __android_log_vprint(int prio, const char *tag, const char *fmt, va_list ap) {
  char text[1024];
  int n = vsnprintf(text, sizeof(text), fmt ? fmt : "", ap);
  if (n < 0) return -1;
  log_emit(prio, tag, text);
  return n;
}

int __android_log_write(int prio, const char *tag, const char *text) {
  if (!text) return -1;
  log_emit(prio, tag, text);
  return (int)strlen(text);
}

int __android_log_buf_write(int bufId, int prio, const char *tag, const char *text) {
  (void)bufId;
  return __android_log_write(prio, tag, text);
}

int __android_log_buf_print(int bufId, int prio, const char *tag, const char *fmt, ...) {
  (void)bufId;
  char text[1024];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(text, sizeof(text), fmt ? fmt : "", ap);
  va_end(ap);
  if (n < 0) return -1;
  log_emit(prio, tag, text);
  return n;
}

// The "bwrite" family writes structured (binary) events into the event buffer.
// The host log has no event-tag vocabulary, so the payload is described instead
// of dropped silently.
int __android_log_bwrite(int32_t tag, const void *payload, size_t len) {
  char text[128];
  snprintf(text, sizeof(text), "(event tag %d, %zu bytes)", (int)tag, len);
  log_emit(ANDROID_LOG_INFO, "bwrite", text);
  (void)payload;
  return 0;
}

int __android_log_btwrite(int32_t tag, char type, const void *payload, size_t len) {
  (void)type;
  return __android_log_bwrite(tag, payload, len);
}

int __android_log_bswrite(int32_t tag, const char *payload) {
  char text[512];
  snprintf(text, sizeof(text), "(event tag %d) %s", (int)tag, payload ? payload : "");
  log_emit(ANDROID_LOG_INFO, "bswrite", text);
  return 0;
}

int __android_log_error_write(int tag, const char *subTag, int32_t uid, const char *data,
                              uint32_t dataLen) {
  char text[512];
  snprintf(text, sizeof(text), "tag=%d sub=%s uid=%d data=%.*s", tag, subTag ? subTag : "?", uid,
           (int)(dataLen > 380u ? 380u : dataLen), data ? data : "");
  log_emit(ANDROID_LOG_ERROR, "error_write", text);
  return 0;
}

// ---------------------------------------------------------------------------
// Abort path.
//
// android_set_abort_message() is what bionic calls just before it kills the
// process on a fatal condition, so on a port the message is the single most
// useful debugging artifact: it goes to the host log immediately instead of
// waiting for a tombstone that will never be written.  bionic's libc also
// exports android_set_abort_message@@LIBC (as a trap stub in the vendor
// sysroot), but that is a different object: what the game libraries resolve
// through liblog.so is this definition.
// ---------------------------------------------------------------------------

static char g_abort_message[512];

void android_set_abort_message(const char *msg) {
  if (!msg) {
    g_abort_message[0] = '\0';
    return;
  }
  snprintf(g_abort_message, sizeof(g_abort_message), "%s", msg);
  log_emit(ANDROID_LOG_FATAL, "abort", g_abort_message);
}

void __android_log_call_aborter(const char *abort_message) {
  if (abort_message) android_set_abort_message(abort_message);
}

void __android_log_default_aborter(const char *abort_message) {
  // bionic's default aborter raises SIGABRT; whether the host process should die
  // is the host's decision, not a logging shim's, so record and return.
  if (abort_message) android_set_abort_message(abort_message);
}

static __android_aborter_function g_aborter = __android_log_default_aborter;

void __android_log_set_aborter(__android_aborter_function aborter) { g_aborter = aborter; }

void __android_log_assert(const char *cond, const char *tag, const char *fmt, ...) {
  char text[640];
  va_list ap;
  va_start(ap, fmt);
  (void)vsnprintf(text, sizeof(text), fmt ? fmt : "", ap);
  va_end(ap);

  char line[800];
  snprintf(line, sizeof(line), "assertion \"%s\" failed: %s", cond ? cond : "?", text);
  log_emit(ANDROID_LOG_FATAL, tag ? tag : "assert", line);
  fprintf(stderr, "[guest-assert] %s: %s\n", tag ? tag : "assert", line);
  fflush(stderr);
  android_set_abort_message(line);

  __android_aborter_function aborter = g_aborter;
  if (aborter) aborter(g_abort_message);
}

// ---------------------------------------------------------------------------
// Priority state.
//
// Callers read this to skip formatting expensive messages; keeping the real
// counter (instead of always saying "yes") means -verbose/-quiet behaviour stays
// observable instead of being silently overridden.
// ---------------------------------------------------------------------------

static int g_min_priority = ANDROID_LOG_DEFAULT;
static const char *g_default_tag = NULL;

int __android_log_is_loggable(int prio, const char *tag, int default_prio) {
  (void)tag;
  int min = (g_min_priority == ANDROID_LOG_DEFAULT) ? default_prio : g_min_priority;
  if (min == ANDROID_LOG_DEFAULT || min == ANDROID_LOG_VERBOSE) return prio >= ANDROID_LOG_VERBOSE;
  return prio >= min;
}

int __android_log_is_loggable_len(int prio, const char *tag, size_t len, int default_prio) {
  (void)len;
  return __android_log_is_loggable(prio, tag, default_prio);
}

int __android_log_is_debuggable(void) { return 0; }

int32_t __android_log_get_minimum_priority(void) { return g_min_priority; }

int32_t __android_log_set_minimum_priority(int32_t priority) { g_min_priority = priority; return priority; }

void __android_log_set_default_tag(const char *tag) { g_default_tag = tag; }

// ---------------------------------------------------------------------------
// Logger objects.
//
// bionic's liblog lets a caller install its own sink; libbase and libcutils do
// this.  Nothing in the game libraries does, but the entry points must exist.
// The default sink is the host log, which is what __android_log_print already
// uses, so a custom sink only needs to be stored and (if set) honoured by
// __android_log_write_log_message.
// ---------------------------------------------------------------------------

static __android_logger_function g_logger = NULL;

void __android_log_set_logger(__android_logger_function logger) { g_logger = logger; }

static void emit_structured_log_message(const struct __android_log_message *log_message) {
  if (!log_message) return;
  const char *tag = log_message->tag ? log_message->tag : g_default_tag;
  log_emit(log_message->priority, tag, log_message->message);
}

void __android_log_stderr_logger(const struct __android_log_message *log_message) {
  emit_structured_log_message(log_message);
}

void __android_log_logd_logger(const struct __android_log_message *log_message) {
  emit_structured_log_message(log_message);
}

void __android_log_logd_logger_with_timestamp(const struct __android_log_message *log_message) {
  // No timestamp field in the ABI; the host log stamps its own lines.
  emit_structured_log_message(log_message);
}

void __android_log_write_log_message(struct __android_log_message *log_message) {
  if (!log_message) return;
  __android_logger_function logger = g_logger;
  if (logger) {
    logger(log_message);
    return;
  }
  emit_structured_log_message(log_message);
}

void __android_log_close(void) {}

// ---------------------------------------------------------------------------
// Security buffer: on device this is a separate, SELinux-guarded log buffer.
// ---------------------------------------------------------------------------

int __android_log_security(void) { return 0; }

int __android_log_security_bswrite(int32_t tag, const char *payload) {
  (void)tag;
  (void)payload;
  return 0;
}

// ---------------------------------------------------------------------------
// Persistent-message log (/data/misc/logd).  There is no persistent store.
// ---------------------------------------------------------------------------

typedef struct { int32_t tv_sec; int32_t tv_nsec; } log_time;

typedef int (*__android_log_pmsg_file_read_fn_local)(log_id_t log_id, struct logger_entry *buf,
                                                     char *prefix, size_t prefix_len);
typedef int (*__android_log_pmsg_file_write_fn_local)(log_id_t log_id, struct logger_entry *buf,
                                                      char *prefix, size_t prefix_len);

int __android_log_pmsg_file_read(log_id_t log_id, int prio, const char *prefix,
                                 void *fn, void *arg) {
  (void)log_id;
  (void)prio;
  (void)prefix;
  (void)fn;
  (void)arg;
  return -1;
}

int __android_log_pmsg_file_write(log_id_t log_id, int prio, const char *filename,
                                  const char *buf, size_t len) {
  (void)log_id;
  (void)prio;
  (void)filename;
  (void)buf;
  (void)len;
  return -1;
}

// ---------------------------------------------------------------------------
// Typed writers (libbase's LOG_STREAM renders through these).
// ---------------------------------------------------------------------------

int __android_log_write_int32(int prio, int32_t value) {
  char text[32];
  snprintf(text, sizeof(text), "%d", (int)value);
  log_emit(prio, "int32", text);
  return 0;
}

int __android_log_write_int64(int prio, int64_t value) {
  char text[32];
  snprintf(text, sizeof(text), "%lld", (long long)value);
  log_emit(prio, "int64", text);
  return 0;
}

int __android_log_write_float32(int prio, float value) {
  char text[32];
  snprintf(text, sizeof(text), "%g", (double)value);
  log_emit(prio, "float32", text);
  return 0;
}

int __android_log_write_string8(int prio, const char *value) {
  if (!value) return -1;
  log_emit(prio, "string", value);
  return 0;
}

int __android_log_write_string8_len(int prio, const char *value, size_t maxlen) {
  if (!value) return -1;
  char text[512];
  size_t n = strnlen(value, sizeof(text));
  if (n > maxlen) n = maxlen;
  memcpy(text, value, n);
  text[(n < sizeof(text)) ? n : sizeof(text) - 1] = '\0';
  log_emit(prio, "string", text);
  return 0;
}

// ---------------------------------------------------------------------------
// Binary reader-side protocol.  The types are opaque here on purpose: no caller
// in the guest can obtain one of these objects, so the layout bionic uses does
// not have to be reproduced -- only the symbol names and the failure contract.
// ---------------------------------------------------------------------------

struct logger;
struct logger_list;
struct log_msg;
struct log_msg_entry;
struct logger_entry;
struct AndroidLogEntry;
struct AndroidLogFormat;
struct EventTagMap;
struct tag_entry;

struct logger_list *android_logger_list_alloc(int mode, unsigned int tail, pid_t pid) {
  (void)mode;
  (void)tail;
  (void)pid;
  return NULL;
}

struct logger_list *android_logger_list_alloc_time(int mode, log_time start, pid_t pid) {
  (void)mode;
  (void)start;
  (void)pid;
  return NULL;
}

void android_logger_list_free(struct logger_list *logger_list) { (void)logger_list; }

struct logger *android_logger_open(struct logger_list *logger_list, log_id_t id) {
  (void)logger_list;
  (void)id;
  return NULL;
}

struct logger_list *android_logger_list_open(log_id_t id, int mode, unsigned int tail, pid_t pid) {
  (void)id;
  (void)mode;
  (void)tail;
  (void)pid;
  return NULL;
}

void android_logger_close(struct logger *logger) { (void)logger; }

int android_logger_list_read(struct logger_list *logger_list, struct log_msg *log_msg) {
  (void)logger_list;
  (void)log_msg;
  return -EINVAL;
}

int android_logger_clear(struct logger *logger) {
  (void)logger;
  return -EINVAL;
}

int android_logger_get_id(struct logger *logger) {
  (void)logger;
  return -EINVAL;
}

int android_logger_get_log_version(struct logger *logger) {
  (void)logger;
  return 0;
}

ssize_t android_logger_get_log_size(struct logger *logger) {
  (void)logger;
  return -EINVAL;
}

ssize_t android_logger_get_log_readable_size(struct logger *logger) {
  (void)logger;
  return -EINVAL;
}

int android_logger_set_log_size(struct logger *logger, unsigned long size) {
  (void)logger;
  (void)size;
  return -EINVAL;
}

int android_logger_get_statistics(struct logger_list *logger_list, char *buf, size_t len) {
  (void)logger_list;
  if (buf && len) buf[0] = '\0';
  return -EINVAL;
}

int android_logger_get_prune_list(struct logger_list *logger_list, char *buf, size_t len) {
  (void)logger_list;
  if (buf && len) buf[0] = '\0';
  return -EINVAL;
}

int android_logger_set_prune_list(struct logger_list *logger_list, const char *buf, size_t len) {
  (void)logger_list;
  (void)buf;
  (void)len;
  return -EINVAL;
}

log_id_t android_name_to_log_id(const char *logName) { (void)logName; return (log_id_t)-1; }

const char *android_log_id_to_name(log_id_t log_id) {
  (void)log_id;
  return "unknown";
}

struct EventTagMap *android_openEventTagMap(const char *filename) {
  (void)filename;
  return NULL;
}

int android_closeEventTagMap(struct EventTagMap *map) {
  (void)map;
  return -EINVAL;
}

const struct tag_entry *android_lookupEventTag(const struct EventTagMap *map, unsigned int tag) {
  (void)map;
  (void)tag;
  return NULL;
}

const char *android_lookupEventFormat(const void *map, unsigned int tag, size_t *len) {
  (void)map;
  (void)tag;
  if (len) *len = 0;
  return NULL;
}

int android_log_processLogBuffer(struct logger_entry *buf, struct AndroidLogEntry *entry) {
  (void)buf;
  (void)entry;
  return -EINVAL;
}

int android_log_processBinaryLogBuffer(struct logger_entry *buf, struct AndroidLogEntry *entry,
                                       const void *eventTagMap, char *messageBuf,
                                       int messageBufLen) {
  (void)buf;
  (void)entry;
  (void)eventTagMap;
  (void)messageBuf;
  (void)messageBufLen;
  return -EINVAL;
}

char *android_log_formatLogLine(struct AndroidLogFormat *format, const struct logger_entry *buf,
                                size_t *len) {
  (void)format;
  (void)buf;
  if (len) *len = 0;
  return NULL;
}

void android_log_printLogLine(struct AndroidLogFormat *format, int fd,
                              const struct logger_entry *buf) {
  (void)format;
  (void)fd;
  (void)buf;
}

struct AndroidLogFormat *android_log_format_new(void) { return NULL; }

void android_log_format_free(struct AndroidLogFormat *format) { (void)format; }

int android_log_addFilterRule(struct AndroidLogFormat *format, const char *filterExpression) {
  (void)format;
  (void)filterExpression;
  return -EINVAL;
}

int android_log_addFilterString(struct AndroidLogFormat *format, const char *filterString) {
  (void)format;
  (void)filterString;
  return -EINVAL;
}

int android_log_shouldPrintLine(struct AndroidLogFormat *format, const char *tag, int prio) {
  (void)format;
  (void)tag;
  (void)prio;
  return 0;
}

void android_log_parser_reset(void *parser) { (void)parser; }

void android_log_reset(void *parser) { (void)parser; }

void android_log_destroy(void **parser) {
  if (parser) *parser = NULL;
}

void *create_android_log_parser(const char *buf, size_t len) {
  (void)buf;
  (void)len;
  // The parser only ever feeds a reader that does not exist here.
  return NULL;
}

void *create_android_logger(int32_t tag) {
  (void)tag;
  return NULL;
}

ssize_t android_log_read_next(void *parser, void *log_msg, size_t len) {
  (void)parser;
  (void)log_msg;
  (void)len;
  return -EINVAL;
}

int android_log_write_list_begin(void *list) {
  (void)list;
  return -EINVAL;
}

int android_log_write_list_end(void *list) {
  (void)list;
  return -EINVAL;
}

int android_log_write_list_buffer(void *list, char **buf) {
  (void)list;
  if (buf) *buf = NULL;
  return -EINVAL;
}

int android_log_write_list(void *list, log_id_t id) {
  (void)list;
  (void)id;
  return -EINVAL;
}
