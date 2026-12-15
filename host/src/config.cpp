#include "config.h"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <sstream>
#include <vector>

namespace phx {
namespace {

std::string Trim(const std::string& s) {
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
  return s.substr(b, e - b);
}

bool ParseBool(const std::string& v, bool fallback) {
  const std::string t = Trim(v);
  if (t == "1" || t == "true" || t == "yes" || t == "on") return true;
  if (t == "0" || t == "false" || t == "no" || t == "off") return false;
  return fallback;
}

int ParseInt(const std::string& v, int fallback, int lo, int hi) {
  char* end = nullptr;
  const long n = std::strtol(v.c_str(), &end, 10);
  if (end == v.c_str() || (end && *end != '\0')) return fallback;
  if (n < lo) return lo;
  if (n > hi) return hi;
  return static_cast<int>(n);
}

// Same, but an out-of-range value is rejected rather than clamped.  Clamping an
// enum turns a corrupt "render_device=99" into kDriIndex, i.e. it silently
// selects a DRI node the player never asked for -- worse than ignoring the line.
int ParseEnum(const std::string& v, int fallback, int lo, int hi) {
  char* end = nullptr;
  const long n = std::strtol(v.c_str(), &end, 10);
  if (end == v.c_str() || (end && *end != '\0')) return fallback;
  if (n < lo || n > hi) return fallback;
  return static_cast<int>(n);
}

std::string Env(const char* name) {
  const char* v = std::getenv(name);
  return v ? std::string(v) : std::string();
}

// Reads a one-line value from /proc/cpuinfo.  Used only to derive a
// manufacturer string when the config leaves it empty.
std::string CpuModelName() {
  std::ifstream f("/proc/cpuinfo");
  std::string line;
  while (std::getline(f, line)) {
    if (line.rfind("model name", 0) == 0) {
      const size_t colon = line.find(':');
      if (colon != std::string::npos) return Trim(line.substr(colon + 1));
    }
  }
  return std::string();
}

std::string HostnameString() {
  char buf[256];
  if (gethostname(buf, sizeof(buf)) != 0) return std::string();
  buf[sizeof(buf) - 1] = '\0';
  return std::string(buf);
}

// Maps a POSIX locale name onto a BCP-47 tag.  Unity's CultureInfo wants the
// dash form, and the guest stub splits on '-' for getLanguage().
std::string LocaleToTag(const std::string& raw) {
  std::string s = Trim(raw);
  const size_t dot = s.find('.');
  if (dot != std::string::npos) s = s.substr(0, dot);
  const size_t at = s.find('@');
  if (at != std::string::npos) s = s.substr(0, at);
  for (char& c : s) {
    if (c == '_') c = '-';
  }
  if (s.empty()) return std::string();
  if (s == "C" || s == "POSIX") return "en-US";
  return s;
}

// Normalizes Chinese locale tags onto forms Unity's Application.systemLanguage
// recognizes.  libunity.so maps "zh-CN" and "zh-SG" to ChineseSimplified and
// "zh-TW"/"zh-HK" to ChineseTraditional, while bare "zh" or script tags like
// "zh-Hans" are not in its table.  Note: zh-CN/zh-SG previously failed at the
// title screen because guest g_networkType defaulted to 0 (NotReachable), which
// made Phigros's CheckAntiAddiction refuse to bypass anti-addiction for
// ChineseSimplified; with g_networkType=2 both Simplified and Traditional boot.
std::string NormalizeLocaleTag(const std::string& tag) {
  std::string lower;
  lower.reserve(tag.size());
  for (char c : tag) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  if (lower == "zh" || lower == "zh-cn" || lower == "zh-hans" ||
      lower == "zh-hans-cn" || lower == "zh-chs") {
    return "zh-CN";
  }
  if (lower == "zh-sg" || lower == "zh-hans-sg") {
    return "zh-SG";
  }
  if (lower == "zh-tw" || lower == "zh-hant" || lower == "zh-hant-tw" || lower == "zh-cht") {
    return "zh-TW";
  }
  if (lower == "zh-hk" || lower == "zh-hant-hk") {
    return "zh-HK";
  }
  return tag;
}

bool MkdirP(const std::string& dir) {
  if (dir.empty()) return false;
  std::string path;
  for (size_t i = 0; i < dir.size(); ++i) {
    path.push_back(dir[i]);
    if (dir[i] == '/' && path.size() > 1) {
      if (mkdir(path.c_str(), 0755) != 0 && errno != EEXIST) return false;
    }
  }
  if (mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) return false;
  return true;
}

}  // namespace

Config& GetConfig() {
  static Config config;
  return config;
}

std::string ConfigPath() {
  const std::string override_path = Env("PHX_CONFIG");
  if (!override_path.empty()) return override_path;
  const std::string xdg = Env("XDG_CONFIG_HOME");
  if (!xdg.empty()) return xdg + "/phx-run/config.ini";
  const std::string home = Env("HOME");
  if (!home.empty()) return home + "/.config/phx-run/config.ini";
  return "phx-run.ini";
}

void LoadConfig() {
  Config& c = GetConfig();
  std::ifstream f(ConfigPath());
  if (!f.is_open()) return;  // absent is normal on first run
  std::string line;
  while (std::getline(f, line)) {
    const size_t hash = line.find('#');
    if (hash != std::string::npos) line = line.substr(0, hash);
    const size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    const std::string key = Trim(line.substr(0, eq));
    const std::string val = Trim(line.substr(eq + 1));
    if (key == "log_level") {
      c.log_level = ParseInt(val, c.log_level, 0, 3);
    } else if (key == "language") {
      c.language = val.empty() ? "auto" : val;
    } else if (key == "render_device") {
      const int n = ParseEnum(val, int(c.render_device), 0, 3);
      c.render_device = static_cast<RenderDevice>(n);
    } else if (key == "render_dri_index") {
      c.render_dri_index = ParseInt(val, c.render_dri_index, -1, 63);
    } else if (key == "device_model") {
      // These become android.os.Build strings and reach the game's UI, so
      // reject anything with a control character rather than passing it on.
      if (val.find_first_of("\n\r\t") == std::string::npos) c.device_model = val;
    } else if (key == "device_manufacturer") {
      if (val.find_first_of("\n\r\t") == std::string::npos) c.device_manufacturer = val;
    } else if (key == "overlay_open") {
      c.overlay_open = ParseBool(val, c.overlay_open);
    } else if (key == "overlay_row") {
      c.overlay_row = ParseInt(val, c.overlay_row, 0, 63);
    } else if (key == "show_perf") {
      c.show_perf = ParseBool(val, c.show_perf);
    } else if (key == "overlay_width_percent") {
      c.overlay_width_percent = ParseInt(val, c.overlay_width_percent, 20, 60);
    } else if (key == "flip_mode") {
      const int n = ParseInt(val, int(c.flip_mode), 0, 180);
      c.flip_mode = n > 0 ? FlipMode::kRotate180 : FlipMode::kNone;
    } else if (key == "osu_mode") {
      c.osu_mode = ParseBool(val, c.osu_mode);
    } else if (key == "osu_key1") {
      c.osu_key1 = ParseOsuKey(val, c.osu_key1);
    } else if (key == "osu_key2") {
      c.osu_key2 = ParseOsuKey(val, c.osu_key2);
    } else if (key == "show_accuracy") {
      c.show_accuracy = ParseBool(val, c.show_accuracy);
    } else if (key == "accuracy_x") {
      c.accuracy_x = ParseInt(val, c.accuracy_x, 0, 1000);
    } else if (key == "accuracy_y") {
      c.accuracy_y = ParseInt(val, c.accuracy_y, 0, 1000);
    } else if (key == "accuracy_font_size") {
      c.accuracy_font_size = ParseInt(val, c.accuracy_font_size, 8, 64);
    } else if (key == "esc_pause_in_game") {
      c.esc_pause_in_game = ParseBool(val, c.esc_pause_in_game);
    } else if (key == "tilde_retry_in_game") {
      c.tilde_retry_in_game = ParseBool(val, c.tilde_retry_in_game);
    } else if (key == "esc_back_nav") {
      c.esc_back_nav = ParseBool(val, c.esc_back_nav);
    }
  }
  SetActiveFlipMode(c.flip_mode);
  SetActiveOsuMode(c.osu_mode);
}

bool SaveConfig(std::string* why) {
  const Config& c = GetConfig();
  const std::string path = ConfigPath();
  const size_t slash = path.rfind('/');
  if (slash != std::string::npos && slash > 0) {
    if (!MkdirP(path.substr(0, slash))) {
      if (why) *why = "cannot create " + path.substr(0, slash);
      return false;
    }
  }
  // Temp file in the same directory, then rename: a crash mid-write can never
  // leave a half-written config behind.
  const std::string tmp = path + ".tmp";
  {
    std::ofstream f(tmp, std::ios::trunc);
    if (!f.is_open()) {
      if (why) *why = "cannot write " + tmp;
      return false;
    }
    f << "# phx-run settings.  Edited by the in-game overlay (TAB).\n"
      << "# Any unrecognised or malformed line keeps its default.\n"
      << "log_level = " << c.log_level << "\n"
      << "language = " << (c.language.empty() ? "auto" : c.language) << "\n"
      << "render_device = " << int(c.render_device) << "\n"
      << "render_dri_index = " << c.render_dri_index << "\n"
      << "device_model = " << c.device_model << "\n"
      << "device_manufacturer = " << c.device_manufacturer << "\n"
      << "overlay_open = " << (c.overlay_open ? 1 : 0) << "\n"
      << "overlay_row = " << c.overlay_row << "\n"
      << "show_perf = " << (c.show_perf ? 1 : 0) << "\n"
      << "overlay_width_percent = " << c.overlay_width_percent << "\n"
      << "flip_mode = " << int(c.flip_mode) << "\n"
      << "osu_mode = " << (c.osu_mode ? 1 : 0) << "\n"
      << "osu_key1 = " << OsuKeyName(c.osu_key1) << "\n"
      << "osu_key2 = " << OsuKeyName(c.osu_key2) << "\n"
      << "show_accuracy = " << (c.show_accuracy ? 1 : 0) << "\n"
      << "accuracy_x = " << c.accuracy_x << "\n"
      << "accuracy_y = " << c.accuracy_y << "\n"
      << "accuracy_font_size = " << c.accuracy_font_size << "\n"
      << "esc_pause_in_game = " << (c.esc_pause_in_game ? 1 : 0) << "\n"
      << "tilde_retry_in_game = " << (c.tilde_retry_in_game ? 1 : 0) << "\n"
      << "esc_back_nav = " << (c.esc_back_nav ? 1 : 0) << "\n";
    if (!f.good()) {
      std::remove(tmp.c_str());
      if (why) *why = "write failed (disk full?) for " + tmp;
      return false;
    }
  }
  if (std::rename(tmp.c_str(), path.c_str()) != 0) {
    std::remove(tmp.c_str());
    if (why) *why = std::string("cannot rename into place: ") + std::strerror(errno);
    return false;
  }
  return true;
}

const char* LogLevelName(int level) {
  switch (level) {
    case 0: return "ERROR";
    case 1: return "WARN";
    case 2: return "INFO";
    default: return "DEBUG";
  }
}

const char* RenderDeviceName(RenderDevice device) {
  switch (device) {
    case RenderDevice::kGpu: return "GPU";
    case RenderDevice::kCpu: return "CPU";
    case RenderDevice::kDriIndex: return "DRI";
    default: return "AUTO";
  }
}

namespace {
std::atomic<int> g_active_flip_mode{0};
std::atomic<bool> g_active_osu_mode{false};
std::atomic<bool> g_osu_touch_blocked{false};

struct OsuKeyMapping {
  int evdev_code;
  char label;
};

constexpr OsuKeyMapping kOsuKeyTable[] = {
    {2, '1'},  {3, '2'},  {4, '3'},  {5, '4'},  {6, '5'},  {7, '6'},
    {8, '7'},  {9, '8'},  {10, '9'}, {11, '0'}, {16, 'Q'}, {17, 'W'},
    {18, 'E'}, {19, 'R'}, {20, 'T'}, {21, 'Y'}, {22, 'U'}, {23, 'I'},
    {24, 'O'}, {25, 'P'}, {30, 'A'}, {31, 'S'}, {32, 'D'}, {33, 'F'},
    {34, 'G'}, {35, 'H'}, {36, 'J'}, {37, 'K'}, {38, 'L'}, {44, 'Z'},
    {45, 'X'}, {46, 'C'}, {47, 'V'}, {48, 'B'}, {49, 'N'}, {50, 'M'},
};
}  // namespace

const char* FlipModeName(FlipMode mode) {
  return mode == FlipMode::kRotate180 ? "180°" : "OFF";
}

FlipMode ActiveFlipMode() {
  const int v = g_active_flip_mode.load(std::memory_order_acquire);
  return v != 0 ? FlipMode::kRotate180 : FlipMode::kNone;
}

void SetActiveFlipMode(FlipMode mode) {
  g_active_flip_mode.store(static_cast<int>(mode), std::memory_order_release);
}

bool ActiveOsuMode() {
  return g_active_osu_mode.load(std::memory_order_acquire);
}

void SetActiveOsuMode(bool enabled) {
  g_active_osu_mode.store(enabled, std::memory_order_release);
  if (!enabled) {
    g_osu_touch_blocked.store(false, std::memory_order_release);
  }
}

bool OsuTouchBlocked() {
  return g_osu_touch_blocked.load(std::memory_order_acquire);
}

void SetOsuTouchBlocked(bool blocked) {
  g_osu_touch_blocked.store(blocked, std::memory_order_release);
}

bool IsOsuBindableEvdevKey(int keycode) {
  return OsuKeyLabelChar(keycode) != '?';
}

char OsuKeyLabelChar(int keycode) {
  for (const OsuKeyMapping& m : kOsuKeyTable) {
    if (m.evdev_code == keycode) return m.label;
  }
  return '?';
}

std::string OsuKeyName(int keycode) {
  const char ch = OsuKeyLabelChar(keycode);
  return ch != '?' ? std::string(1, ch) : std::string("?");
}

int ParseOsuKey(const std::string& val, int fallback) {
  if (val.size() == 1) {
    char ch = val[0];
    if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    for (const OsuKeyMapping& m : kOsuKeyTable) {
      if (m.label == ch) return m.evdev_code;
    }
  }
  const int parsed = ParseInt(val, -1, 0, 255);
  if (IsOsuBindableEvdevKey(parsed)) return parsed;
  return IsOsuBindableEvdevKey(fallback) ? fallback : 44;
}

std::string EffectiveLanguage() {
  const Config& c = GetConfig();
  if (!c.language.empty() && c.language != "auto") {
    const std::string tag = LocaleToTag(c.language);
    if (!tag.empty()) return NormalizeLocaleTag(tag);
  }
  // LC_ALL beats LC_MESSAGES beats LANG, matching POSIX.
  for (const char* name : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
    const std::string tag = LocaleToTag(Env(name));
    if (!tag.empty()) return NormalizeLocaleTag(tag);
  }
  return "en-US";
}

std::string EffectiveDeviceModel() {
  const Config& c = GetConfig();
  if (!c.device_model.empty()) return c.device_model;
  const std::string host = HostnameString();
  if (!host.empty()) return host;
  const std::string cpu = CpuModelName();
  if (!cpu.empty()) return cpu;
  return "phx-run";
}

std::string EffectiveDeviceManufacturer() {
  const Config& c = GetConfig();
  if (!c.device_manufacturer.empty()) return c.device_manufacturer;
  const std::string cpu = CpuModelName();
  if (!cpu.empty()) {
    // Take the vendor token before the first space, upper-cased: "AMD Ryzen 7
    // 5700X" -> "AMD", "Intel(R) Core(TM)" -> "INTEL".
    std::string vendor = cpu.substr(0, cpu.find(' '));
    const size_t paren = vendor.find('(');
    if (paren != std::string::npos) vendor = vendor.substr(0, paren);
    if (!vendor.empty()) {
      for (char& ch : vendor) {
        if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
      }
      return vendor;
    }
  }
  return "Linux";
}

std::vector<std::string> ListDriDevices() {
  std::vector<std::string> out;
  DIR* dir = opendir("/dev/dri");
  if (!dir) return out;
  while (struct dirent* ent = readdir(dir)) {
    const std::string name = ent->d_name;
    if (name.rfind("card", 0) != 0) continue;
    const std::string path = "/dev/dri/" + name;
    struct stat st;
    if (stat(path.c_str(), &st) != 0) continue;
    // Read the driver name so the picker can say "card0 (amdgpu)" rather than
    // making the player guess which card is the discrete one.
    std::string driver;
    {
      std::ifstream f("/sys/class/drm/" + name + "/device/driver/module");
      (void)f;
      char link[256];
      const ssize_t n = readlink(("/sys/class/drm/" + name + "/device/driver").c_str(),
                                 link, sizeof(link) - 1);
      if (n > 0) {
        link[n] = '\0';
        const std::string target(link);
        driver = target.substr(target.rfind('/') + 1);
      }
    }
    out.push_back(name + (driver.empty() ? "" : " (" + driver + ")"));
  }
  closedir(dir);
  return out;
}

bool ApplyRenderDeviceEnvironment(std::string* why_not) {
  const Config& c = GetConfig();
  auto fail = [&](const char* msg) {
    if (why_not) *why_not = msg;
    return false;
  };
  switch (c.render_device) {
    case RenderDevice::kAuto:
      unsetenv("DRI_PRIME");
      unsetenv("LIBGL_ALWAYS_SOFTWARE");
      return true;
    case RenderDevice::kGpu:
      setenv("DRI_PRIME", "1", 1);
      setenv("LIBGL_ALWAYS_SOFTWARE", "0", 1);
      return true;
    case RenderDevice::kCpu:
      unsetenv("DRI_PRIME");
      setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
      return true;
    case RenderDevice::kDriIndex: {
      if (c.render_dri_index < 0) return fail("no DRI index chosen");
      char path[64];
      std::snprintf(path, sizeof(path), "/dev/dri/card%d", c.render_dri_index);
      if (access(path, R_OK | W_OK) != 0) {
        return fail("cannot open the chosen DRI device");
      }
      // Mesa has no per-node selector, so point it at the node through the
      // loader path and disable its own picking.
      setenv("__GLX_VENDOR_LIBRARY_NAME", "mesa", 1);
      setenv("LIBGL_ALWAYS_SOFTWARE", "0", 1);
      // The kernel exposes the chosen node as its own DRM master only when
      // DRI_PRIME names the render node; cardN maps to renderD128+N.
      char render_node[96];
      std::snprintf(render_node, sizeof(render_node), "/dev/dri/renderD%d",
                    128 + c.render_dri_index);
      if (access(render_node, R_OK | W_OK) == 0) {
        setenv("DRI_PRIME", render_node + std::strlen("/dev/dri/"), 1);
      } else {
        setenv("DRI_PRIME", std::to_string(c.render_dri_index).c_str(), 1);
      }
      return true;
    }
  }
  return fail("unknown render device");
}

}  // namespace phx
