// Host identity hostcalls: what the guest reports to the game about this machine.
//
// The adapter used to hard-code a spoofed Huawei tablet because the HarmonyOS
// target really was one, and the game compares android.os.Build strings against
// known device names.  On a desktop that is simply wrong, and it also hides the
// user's own machine from anything that reports it, so the launcher answers with
// the real values from config (or derived from the host) instead.
//
// Every function has the same shape as the other string hostcalls: write at most
// `cap` bytes (no NUL needed), return the byte count, or 0 for "unavailable".
#include "config.h"
#include "phx/hostcall.h"

#include <cstring>
#include <string>

namespace phx {
namespace {

// Copies at most `cap` bytes and reports the length actually written.  A value
// that does not fit is reported as unavailable rather than truncated, because a
// half model name is worse than the previous default.
uint64_t WriteString(const std::string& value, uint64_t* x) {
  const uint64_t cap = x[1];
  void* out = reinterpret_cast<void*>(x[0]);
  if (!out || cap == 0) return 0;
  if (value.empty() || value.size() >= cap) return 0;
  std::memcpy(out, value.data(), value.size());
  return value.size();
}

void HostIdentityLanguage(uint64_t* x, Vec128*) { x[0] = WriteString(EffectiveLanguage(), x); }

void HostIdentityDeviceModel(uint64_t* x, Vec128*) {
  x[0] = WriteString(EffectiveDeviceModel(), x);
}

void HostIdentityManufacturer(uint64_t* x, Vec128*) {
  x[0] = WriteString(EffectiveDeviceManufacturer(), x);
}

}  // namespace

void RegisterIdentityHostFns() {
  RegisterHostFn("phx.identity.language", HostIdentityLanguage);
  RegisterHostFn("phx.identity.device_model", HostIdentityDeviceModel);
  RegisterHostFn("phx.identity.manufacturer", HostIdentityManufacturer);
}

}  // namespace phx
