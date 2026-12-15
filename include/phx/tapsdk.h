// Device-code login state published by the TapTap helper.
//
// The helper (tools/tapsdk_helper.py) owns the OAuth device-code flow.  Until
// now the verification URL and the user code only ever reached stderr, which a
// player who started the game from a launcher never sees -- the login could not
// be completed at all.  The helper now also writes an unsolicited `S <json>`
// line on its stdout, host/src/tapsdk.cpp caches it under a mutex, and the
// window overlay (host/platform/window_wayland.cpp) renders it as a login card.
//
// This header is the only bridge between those two: it deliberately exposes a
// snapshot rather than the helper's internals, so the overlay thread never
// touches the SDK transport.
#ifndef PHX_TAPSDK_H
#define PHX_TAPSDK_H

#include <cstdint>
#include <string>

namespace phx {

struct TapLoginStatus {
  enum State : int {
    kNone = 0,     // no login attempted, or logged out
    kPending = 1,  // device code issued (or being fetched); player must authorise
    kDone = 2,     // token acquired
    kFailed = 3,   // the flow failed or the code expired
  };

  int state = kNone;
  // Verification URL the player opens, and the short code they type there.
  // Neither is a credential; the device code that buys the token is NOT exposed.
  std::string url;
  std::string complete_url;  // pre-filled URL (the helper's qrcode_url)
  std::string code;
  std::string error;         // machine token from the service, empty unless failed
  int64_t lifetime_seconds = 0;
  // Bumped on every state change, so the overlay can tell "same pending code"
  // from "a new code was issued" and re-show a card the player dismissed.
  uint64_t seq = 0;
};

// Copies the current state.  Returns true when a helper has ever reported one;
// a false return means the TapTap SDK has not been touched in this run.
bool TapLoginStatusGet(TapLoginStatus* out);

}  // namespace phx

#endif  // PHX_TAPSDK_H