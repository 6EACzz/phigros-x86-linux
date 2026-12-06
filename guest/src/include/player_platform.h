/*
 * player_platform.h - Linux/x86_64 guest port of the adapter's HarmonyOS player platform.
 *
 * The adapter's original header pulled in <napi/native_api.h> for one function
 * (ReaExportPlatform) that only exists to publish an ArkTS module.  Nothing that the
 * JNI layer calls needs napi, so the port keeps the exact same C++ declarations and
 * simply drops the ArkTS entry point: the same translation units compile unchanged
 * while the guest no longer depends on the HarmonyOS runtime at all.
 *
 * Implemented by guest/src/platform_stubs.cpp (frame clock and exit request) and by
 * whatever the platform agent supplies for keyboard/dialog surfaces.
 */
#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct ReaKeyboardState {
    uint32_t revision = 0, session = 0;
    bool visible = false, secure = false, multiline = false;
    int type = 0, limit = 0, start = 0, length = 0;
    std::string text, hint;
};

struct ReaKeyboardEvent {
    uint32_t session = 0;
    int status = 0, start = 0, length = 0;  /* 0 edit, 1 submit, 2 cancel, 3 visibility */
    std::string text;
};

void ReaShowKeyboard(const ReaKeyboardState &state);
void ReaChangeKeyboard(const char *text, int limit = -1, int start = -1, int length = 0);
void ReaHideKeyboard();
std::vector<ReaKeyboardEvent> ReaTakeKeyboardEvents();

void ReaRequestPlayerExit(const char *reason);

struct ReaDialogState {
    uint32_t revision = 0, session = 0;
    int kind = 0;
    bool visible = false, cancelable = false;
    std::string title, message;
    std::vector<std::string> buttons;
};

struct ReaDialogResult {
    std::string target, method, argument;
};

void ReaShowNativeDialog(const ReaDialogState &state);
void ReaDismissNativeDialog();
std::vector<ReaDialogResult> ReaTakeDialogResults();

/*
 * Frame clock.  On HarmonyOS these came from the ArkUI display sync callback; on Linux
 * they are derived from `phx.clock.vsync_ns` / `phx.clock.now_ns` so the engine's
 * Choreographer shim still sees a monotonic display timeline.
 */
extern "C" void ReaDisplayFrame(uint64_t timestamp, uint64_t targetTimestamp);
extern "C" double ReaDisplayRefreshRate();
extern "C" int64_t ReaNextFrameDelayNs(int64_t minimumDelayNs);
