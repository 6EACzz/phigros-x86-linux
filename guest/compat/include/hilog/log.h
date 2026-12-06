// HarmonyOS hilog -> Linux/x86_64 guest compat.
//
// The adapter sources are written against HarmonyOS' hilog NDK:
//
//     OH_LOG_Print(LOG_APP, LOG_INFO, 0x0000, "TransAsset", "entries=%{public}zu", n);
//
// Two differences from a plain printf are handled here, and both matter because
// the adapter's format strings are full of them:
//
//   * the privacy marker "%{public}" (and "%{private}") is not a printf
//     conversion; it is stripped, so "%{public}zu" becomes "%zu";
//   * logging must not go straight to the process' stderr, because guest stderr
//     is a bionic fd that the host may not be draining.  The formatted line is
//     sent through the documented `phx.log.write` hostcall when the host has
//     registered it, and falls back to stderr otherwise (host-side unit tests,
//     and the very early guest boot before hostcalls are live).
//
// OH_LOG_Print is a real function in the guest (see guest/compat/oh_compat.cpp)
// rather than a macro, so a call site only needs this header.
#pragma once

#include <stdarg.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum LogType {
  LOG_APP = 0,
  LOG_SYSTEM = 1,
  LOG_BASE = 2,
} LogType;

typedef enum LogLevel {
  LOG_DEBUG = 3,
  LOG_INFO = 4,
  LOG_WARN = 5,
  LOG_ERROR = 6,
  LOG_FATAL = 7,
} LogLevel;

/* HarmonyOS' NDK spells the levels with an OH_ prefix as well; accept both. */
#define LOG_LEVEL_DEBUG LOG_DEBUG
#define LOG_LEVEL_INFO LOG_INFO
#define LOG_LEVEL_WARN LOG_WARN
#define LOG_LEVEL_ERROR LOG_ERROR
#define LOG_LEVEL_FATAL LOG_FATAL

// Formatted line, privacy markers stripped.  Returns the number of bytes that
// were written to the log (0 when even the fallback failed).
int OH_LOG_Print(LogType type, LogLevel level, unsigned int domain, const char *tag, const char *fmt, ...)
    __attribute__((format(printf, 5, 6)));
int OH_LOG_VPrint(LogType type, LogLevel level, unsigned int domain, const char *tag, const char *fmt, va_list ap);

// Exposed for the oh_compat unit test: strip "%{public}"/"%{private}" markers.
// Returns the output length (excluding NUL); *truncated is set when the result
// did not fit.  Never reads past the NUL of `in`.
size_t OH_LOG_StripPrivacy(const char *in, char *out, size_t capacity, int *truncated);

#ifdef __cplusplus
}  // extern "C"
#endif
