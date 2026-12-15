// Persistent launcher configuration: the single source of truth for every
// setting the overlay menu exposes.
//
// Nothing in here depends on the guest or on the game, so the whole file can be
// exercised by a standalone test.  The format is deliberately a flat
// `key=value` text file rather than JSON: the user is expected to hand-edit it
// when something goes wrong, and a file that cannot be parsed at all is much
// easier to diagnose than a JSON syntax error.
#ifndef PHX_CONFIG_H
#define PHX_CONFIG_H

#include <string>
#include <vector>

namespace phx {

enum class LogLevel : int {
  kError = 0,
  kWarn = 1,
  kInfo = 2,
  kDebug = 3,
};

enum class RenderDevice : int {
  kAuto = 0,       // whatever Mesa picks
  kGpu = 1,        // force the discrete GPU (DRI_PRIME=1)
  kCpu = 2,        // force software rasterisation
  kDriIndex = 3,   // force /dev/dri/card<render_dri_index>
};

enum class FlipMode : int {
  kNone = 0,          // normal orientation
  kRotate180 = 1,     // 180-degree rotation (mobile "转板")
};

struct Config {
  int log_level = int(LogLevel::kInfo);
  // "auto" (follow the host locale), or a BCP-47 tag such as "zh-CN"/"en-US".
  std::string language = "auto";
  RenderDevice render_device = RenderDevice::kAuto;
  // Only meaningful when render_device == kDriIndex.
  int render_dri_index = -1;
  // Empty means "derive it" -- see EffectiveDeviceModel/Manufacturer.
  std::string device_model;
  std::string device_manufacturer;
  bool overlay_open = false;
  int overlay_row = 0;
  bool show_perf = true;
  int overlay_width_percent = 34;
  FlipMode flip_mode = FlipMode::kNone;
  bool osu_mode = false;
  int osu_key1 = 44;  // Linux evdev KEY_Z
  int osu_key2 = 45;  // Linux evdev KEY_X
  bool show_accuracy = false;
  // Accuracy HUD anchor: the text's top-right corner sits at
  // (accuracy_x / 1000 of window width, accuracy_y / 1000 of window height).
  // The anchor is the text's top-right corner so the HUD stays right-aligned
  // as its value changes width.
  int accuracy_x = 960;
  int accuracy_y = 110;
  // Logical pixels at a 720p window height; scaled with the window height.
  int accuracy_font_size = 21;
  bool esc_pause_in_game = false;
  bool tilde_retry_in_game = false;
  bool esc_back_nav = false;
};

// The process-wide config.  LoadConfig() must be called before it is used.
Config& GetConfig();

// Resolution order: PHX_CONFIG, then $XDG_CONFIG_HOME/phx-run/config.ini,
// then $HOME/.config/phx-run/config.ini, then ./phx-run.ini.
std::string ConfigPath();

// Reads ConfigPath().  Missing file is not an error (defaults are used); a
// malformed line is skipped and the rest is kept.
void LoadConfig();

// Writes ConfigPath() atomically (temp file + rename).  Returns false with
// *why filled in on failure -- callers surface that in the menu rather than
// pretending the setting was saved.
bool SaveConfig(std::string* why);

const char* LogLevelName(int level);
const char* RenderDeviceName(RenderDevice device);
const char* FlipModeName(FlipMode mode);

// Thread-safe active flip mode for input/compositor paths.
FlipMode ActiveFlipMode();
void SetActiveFlipMode(FlipMode mode);

// Thread-safe active osu!std fun mode and A-Z / 0-9 evdev keybind helpers.
bool ActiveOsuMode();
void SetActiveOsuMode(bool enabled);
// True only while osu! mode is enabled AND the game is in active gameplay
// (in Level, playing, not paused).  Touch/pointer game input is suppressed
// while this holds; pause screens and menus keep receiving touch input.
bool OsuTouchBlocked();
void SetOsuTouchBlocked(bool blocked);
bool IsOsuBindableEvdevKey(int keycode);
char OsuKeyLabelChar(int keycode);
std::string OsuKeyName(int keycode);
int ParseOsuKey(const std::string& val, int fallback);

// The language tag the guest should report, honouring config.language and
// otherwise falling back to LC_ALL > LC_MESSAGES > LANG.  Never empty.
std::string EffectiveLanguage();

// What android.os.Build.MODEL/DEVICE/PRODUCT should report: the configured
// value, else the hostname, else the CPU model name, else "phx-run".
std::string EffectiveDeviceModel();

// What android.os.Build.MANUFACTURER/BRAND should report: the configured
// value, else the upper-cased CPU vendor token, else "Linux".
std::string EffectiveDeviceManufacturer();

// One entry per /dev/dri/card* node, e.g. "/dev/dri/card0 (amdgpu)".  Empty on
// a machine with no DRI nodes.
std::vector<std::string> ListDriDevices();

// Applies render_device to this process's environment (DRI_PRIME,
// LIBGL_ALWAYS_SOFTWARE, __GLX_VENDOR_LIBRARY_NAME).  Call before the GL
// library is opened -- Mesa caches the choice, so a later change has no effect
// until the next start.  Returns false with *why_not filled in when the
// requested device does not exist, so the caller can fall back to kAuto.
bool ApplyRenderDeviceEnvironment(std::string* why_not);

}  // namespace phx

#endif  // PHX_CONFIG_H
