// Configuration shared by the support modules.
//
// The HarmonyOS adapter baked its sandbox paths ("/data/storage/el2/base/...")
// into each module.  On Linux the guest is re-pointed by the host: /data maps to
// the host's --data directory, so the same spellings still resolve, but every
// path can now be overridden from the host environment instead.  phx.getenv is
// used rather than getenv(3) because the environment that matters belongs to the
// host process, not to the guest image.
#pragma once

#include <string>

#include "phx_guest_abi.h"

namespace phx_support {

// Returns `name` from the host environment, or `fallback` when unset/empty.
inline std::string Env(const char *name, const char *fallback) {
  char buffer[4096];
  const int64_t n = phx_hc_getenv(name, buffer, sizeof(buffer));
  if (n > 0) return std::string(buffer, (size_t)n);
  return std::string(fallback);
}

}  // namespace phx_support

/* Environment variables that override the adapter's hard-coded paths. */
#define PHX_ENV_PREFS_ROOT "PHX_PREFS_ROOT"
#define PHX_ENV_IL2CPP_DIR "PHX_IL2CPP_DATA_DIR"
#define PHX_ENV_ASSET_ROOT "PHX_ASSET_ROOT"
#define PHX_ENV_ASSET_CACHE "PHX_ASSET_CACHE"
