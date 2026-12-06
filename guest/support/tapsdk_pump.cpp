// Guest side of the TapTap SDK bridge: moves bridge requests to the host and
// host replies back into the guest queue.
//
// This is the half that was missing.  ReaSdkEnqueue has always pushed requests
// onto a queue, and ReaDeliverSdkCallback has always known how to hand a reply
// to the managed proxy -- but nothing ever called ReaSdkTakeRequests, so the
// queue grew and no callback was ever delivered.  Phigros issues
// registerLoginCallback (with a proxy) the moment the player presses the TapTap
// button, and then waits for that proxy's onResult forever.
//
// The transport is two hostcalls, phx.sdk.request and phx.sdk.poll, both
// implemented in host/src/tapsdk.cpp.  The host owns TLS and the OAuth flow
// through a helper process; this file stays a thin, allocation-light pump.
//
// Threading: PumpSdkBridge runs on the Unity host thread, next to the existing
// ReaSdkDrainReplies() call, because that is the only thread allowed to enter
// managed code.  The hostcalls themselves are cheap and never block.

#include "tap_sdk_bridge.h"
#include "phx_guest_abi.h"

#include <hilog/log.h>

#include <cstring>
#include <string>
#include <vector>

namespace {

// One hostcall every N pump iterations is plenty: the login flow is
// human-paced, and this keeps the pump off the hostcall path while a chart is
// being played.
constexpr int kPollEvery = 6;
int g_pumpIter = 0;

// A bridge request is {"service":..,"method":..,"args":..,...}.  The host needs
// the method name to decide what to do, and the guest must not hand the host a
// payload it cannot parse.  This is a deliberately tiny scanner rather than a
// JSON parser: the payload is produced by the guest itself, so the only thing
// that matters is that we do not misread it, and a full parser would drag a
// dependency into the guest for no benefit.
std::string ExtractMethod(const std::string &json) {
    const char *key = "\"method\"";
    size_t at = json.find(key);
    if (at == std::string::npos) return {};
    at = json.find(':', at + std::strlen(key));
    if (at == std::string::npos) return {};
    at = json.find('"', at + 1);
    if (at == std::string::npos) return {};
    size_t end = at + 1;
    // The method name is a plain identifier; a backslash would mean we are
    // looking at something else, so stop rather than guess.
    while (end < json.size() && json[end] != '"' && json[end] != '\\') ++end;
    if (end >= json.size() || json[end] != '"') return {};
    return json.substr(at + 1, end - at - 1);
}

}  // namespace

// Called once per frame from the Unity host thread, next to
// ReaSdkDrainReplies().  Sends every queued request to the host and brings
// back at most one reply per call.
void ReaPumpSdkBridge() {
    std::vector<ReaSdkRequest> batch = ReaSdkTakeRequests();
    for (const ReaSdkRequest &req : batch) {
        const std::string method = ExtractMethod(req.command);
        OH_LOG_Print(LOG_APP, LOG_INFO, 0, "TransSdk",
                     "SDK_FORWARD id=%{public}u method=%{public}s bytes=%{public}zu",
                     req.id, method.c_str(), req.command.size());
        const uint64_t accepted = phx_hc3(PHX_HC_SDK_REQUEST,
                                          (uint64_t)(uintptr_t)req.command.data(),
                                          (uint64_t)req.command.size(),
                                          (uint64_t)req.id);
        if (!accepted) {
            // The host could not take it (no helper, or the pipe is gone).
            // Leave it dropped rather than retrying forever: a request that
            // cannot be answered must not wedge the pump.
            OH_LOG_Print(LOG_APP, LOG_WARN, 0, "TransSdk",
                         "SDK_FORWARD_FAILED id=%{public}u method=%{public}s",
                         req.id, method.c_str());
        }
    }

    if ((g_pumpIter++ % kPollEvery) != 0) return;

    // 8 KiB is far more than any TapTap reply (the largest observed field set is
    // a profile plus a token, a few hundred bytes).
    static char buffer[8192];
    for (int i = 0; i < 8; ++i) {
        uint64_t id = 0;
        const uint64_t n = phx_hc3(PHX_HC_SDK_POLL, (uint64_t)(uintptr_t)buffer,
                                   (uint64_t)sizeof(buffer), (uint64_t)(uintptr_t)&id);
        if (n == 0) break;
        if (n >= sizeof(buffer)) continue;  // truncated: never deliver a partial payload
        buffer[n] = '\0';
        // `finished` is true for every reply this bridge produces: each request
        // in the TapTap flow is a single-shot query or a one-shot notification,
        // and the login callback proxy is released when the login completes.
        // A persistent-callback design would need the host to say when the
        // stream ends; none of the observed requests asks for that.
        if (!ReaSdkReply((uint32_t)id, std::string(buffer, (size_t)n), true)) {
            OH_LOG_Print(LOG_APP, LOG_WARN, 0, "TransSdk",
                         "SDK_REPLY_REJECTED id=%{public}llu bytes=%{public}llu",
                         (unsigned long long)id, (unsigned long long)n);
        }
    }
}
