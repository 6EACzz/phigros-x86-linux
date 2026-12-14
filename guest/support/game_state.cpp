// Live Unity/IL2CPP scene & score telemetry and host-triggered quick actions.
// Runs exclusively on the Unity render thread (ReaUnityMain) via ReaPollGameState().
#include <dlfcn.h>
#include <time.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include <hilog/log.h>
#include "phx_guest_abi.h"

namespace {

int64_t MonoNs() {
  struct timespec ts{};
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

struct Il2CppApi {
  bool tried_load = false;
  bool ready = false;
  void* lib = nullptr;

  void* (*domain_get)() = nullptr;
  const void** (*domain_get_assemblies)(void*, size_t*) = nullptr;
  void* (*assembly_get_image)(const void*) = nullptr;
  const char* (*image_get_name)(void*) = nullptr;
  void* (*class_from_name)(void*, const char*, const char*) = nullptr;
  const void* (*class_get_type)(void*) = nullptr;
  void* (*type_get_object)(const void*) = nullptr;
  void* (*class_get_field_from_name)(void*, const char*) = nullptr;
  size_t (*field_get_offset)(void*) = nullptr;
  void (*field_get_value)(void*, void*, void*) = nullptr;
  void* (*class_get_method_from_name)(void*, const char*, int) = nullptr;
  void* (*runtime_invoke)(void*, void*, void**, void**) = nullptr;
  void* (*object_get_class)(void*) = nullptr;
  void* (*object_unbox)(void*) = nullptr;
  int (*string_length)(void*) = nullptr;
  const char16_t* (*string_chars)(void*) = nullptr;
  void* (*resolve_icall)(const char*) = nullptr;
  void* (*array_new)(void*, uintptr_t) = nullptr;
  uint32_t (*array_length)(void*) = nullptr;
  uint32_t (*array_object_header_size)() = nullptr;
  uint32_t (*gchandle_new)(void*, bool) = nullptr;
  uint32_t (*gchandle_new_weakref)(void*, bool) = nullptr;
  void* (*gchandle_get_target)(uint32_t) = nullptr;
  void (*gchandle_free)(uint32_t) = nullptr;

  // Images
  void* img_core = nullptr;
  void* img_ui = nullptr;
  void* img_game = nullptr;

  // Unity icalls
  void (*icall_get_active_scene)(int32_t* out_handle) = nullptr;
  int32_t (*icall_scene_build_index)(int32_t handle) = nullptr;
  void* (*icall_scene_path)(int32_t handle) = nullptr;
  void* (*icall_find_objects)(void* sys_type, uint8_t include_inactive) = nullptr;
  int32_t (*icall_screen_w)() = nullptr;
  int32_t (*icall_screen_h)() = nullptr;

  // Cached classes, type objects (GC-pinned), fields, and methods
  void* klass_vector3 = nullptr;
  void* klass_component = nullptr;
  void* klass_behaviour = nullptr;
  void* klass_gameobject = nullptr;
  void* klass_recttransform = nullptr;
  void* klass_rectutility = nullptr;
  void* klass_canvas = nullptr;
  void* klass_button = nullptr;

  void* m_comp_get_gameobject = nullptr;
  void* m_comp_get_transform = nullptr;
  void* m_beh_get_active_enabled = nullptr;
  void* m_go_get_active_hier = nullptr;
  void* m_go_get_component = nullptr;
  void* m_rt_get_world_corners = nullptr;
  void* m_rtutil_world_to_screen = nullptr;
  void* m_canvas_get_render_mode = nullptr;
  void* m_canvas_get_world_camera = nullptr;
  void* m_button_press = nullptr;

  void* type_canvas = nullptr;
  void* type_button = nullptr;

  // Game classes
  void* klass_score = nullptr;
  void* f_score_perfect = nullptr;
  void* f_score_good = nullptr;
  void* f_score_bad = nullptr;
  void* f_score_miss = nullptr;
  void* f_score_combo = nullptr;
  void* f_score_maxcombo = nullptr;
  void* f_score_score = nullptr;
  void* f_score_percent = nullptr;
  void* f_score_text = nullptr;
  void* type_score = nullptr;

  void* klass_progress = nullptr;
  void* f_prog_is_playing = nullptr;
  void* f_prog_score_ctrl = nullptr;
  void* f_prog_game_canvas = nullptr;
  void* m_prog_on_app_pause = nullptr;
  void* type_progress = nullptr;

  void* klass_pause = nullptr;
  void* type_pause = nullptr;

  void* klass_judge = nullptr;
  void* f_judge_retry_btn = nullptr;
  void* type_judge = nullptr;

  void* klass_collections = nullptr;
  void* type_collections = nullptr;

  void* klass_chapter_sel = nullptr;
  void* type_chapter_sel = nullptr;

  void* klass_setting = nullptr;
  void* f_setting_license_bg = nullptr;
  void* m_setting_close_license = nullptr;

  struct BackController {
    const char* name;
    void* klass;
    void* type_obj;
    void* m_back;
  };
  std::vector<BackController> back_controllers;
};

Il2CppApi g_api;

// Cached per-scene weak GC handles (cleared automatically on scene change).
int32_t g_cached_scene_handle = 0;
uint32_t g_weak_progress = 0;
uint32_t g_weak_score = 0;
uint32_t g_weak_judge = 0;
int64_t g_last_find_ns = 0;

uint32_t g_last_action_seq = 0;
int g_retry_stage = 0;      // 0=idle, 1=wait pause ui before pressing retry
int64_t g_retry_stage_ns = 0;
int64_t g_last_poll_ns = 0;
PhxGameTelemetry g_last_report{};

struct ScheduledTap {
  bool active = false;
  int remaining_taps = 0;
  bool is_down = false;
  float x = 0.0f;
  float y = 0.0f;
  int64_t next_step_ns = 0;
};
ScheduledTap g_tap;

void ScheduleSyntheticTaps(float x, float y, int count) {
  const int64_t now = MonoNs();
  PhxInputEvent ev{};
  ev.time_ns = now;
  ev.x = x;
  ev.y = y;
  ev.action = PHX_INPUT_DOWN;
  ev.pointer_id = 0;
  phx_hc1(PHX_HC_INPUT_INJECT, reinterpret_cast<uint64_t>(&ev));
  g_tap.active = true;
  g_tap.remaining_taps = count;
  g_tap.is_down = true;
  g_tap.x = x;
  g_tap.y = y;
  g_tap.next_step_ns = now + 80000000LL;  // 80ms hold across engine frames
}

void TickScheduledTaps(int64_t now) {
  if (!g_tap.active || now < g_tap.next_step_ns) return;
  PhxInputEvent ev{};
  ev.time_ns = now;
  ev.x = g_tap.x;
  ev.y = g_tap.y;
  ev.pointer_id = 0;
  if (g_tap.is_down) {
    ev.action = PHX_INPUT_UP;
    phx_hc1(PHX_HC_INPUT_INJECT, reinterpret_cast<uint64_t>(&ev));
    g_tap.is_down = false;
    --g_tap.remaining_taps;
    if (g_tap.remaining_taps <= 0) {
      g_tap.active = false;
    } else {
      g_tap.next_step_ns = now + 70000000LL;
    }
  } else {
    ev.action = PHX_INPUT_DOWN;
    phx_hc1(PHX_HC_INPUT_INJECT, reinterpret_cast<uint64_t>(&ev));
    g_tap.is_down = true;
    g_tap.next_step_ns = now + 80000000LL;
  }
}

void ClearWeakRefs() {
  if (g_api.gchandle_free) {
    if (g_weak_progress) g_api.gchandle_free(g_weak_progress);
    if (g_weak_score) g_api.gchandle_free(g_weak_score);
    if (g_weak_judge) g_api.gchandle_free(g_weak_judge);
  }
  g_weak_progress = 0;
  g_weak_score = 0;
  g_weak_judge = 0;
  g_last_find_ns = 0;
}

void* GetTypeObject(void* klass) {
  if (!klass || !g_api.class_get_type || !g_api.type_get_object) return nullptr;
  const void* t = g_api.class_get_type(klass);
  if (!t) return nullptr;
  void* obj = g_api.type_get_object(t);
  if (obj && g_api.gchandle_new) {
    (void)g_api.gchandle_new(obj, false);
  }
  return obj;
}

bool EnsureApi() {
  if (g_api.ready) return true;
  if (!g_api.lib) {
    g_api.lib = dlopen("libil2cpp.so", RTLD_NOW | RTLD_NOLOAD);
    if (!g_api.lib) return false;
  }

#define LOAD_SYM(field, name)                                              \
  do {                                                                     \
    if (!g_api.field) {                                                    \
      g_api.field = reinterpret_cast<decltype(g_api.field)>(               \
          dlsym(g_api.lib, name));                                         \
    }                                                                      \
  } while (0)

  LOAD_SYM(domain_get, "il2cpp_domain_get");
  LOAD_SYM(domain_get_assemblies, "il2cpp_domain_get_assemblies");
  LOAD_SYM(assembly_get_image, "il2cpp_assembly_get_image");
  LOAD_SYM(image_get_name, "il2cpp_image_get_name");
  LOAD_SYM(class_from_name, "il2cpp_class_from_name");
  LOAD_SYM(class_get_type, "il2cpp_class_get_type");
  LOAD_SYM(type_get_object, "il2cpp_type_get_object");
  LOAD_SYM(class_get_field_from_name, "il2cpp_class_get_field_from_name");
  LOAD_SYM(field_get_offset, "il2cpp_field_get_offset");
  LOAD_SYM(field_get_value, "il2cpp_field_get_value");
  LOAD_SYM(class_get_method_from_name, "il2cpp_class_get_method_from_name");
  LOAD_SYM(runtime_invoke, "il2cpp_runtime_invoke");
  LOAD_SYM(object_get_class, "il2cpp_object_get_class");
  LOAD_SYM(object_unbox, "il2cpp_object_unbox");
  LOAD_SYM(string_length, "il2cpp_string_length");
  LOAD_SYM(string_chars, "il2cpp_string_chars");
  LOAD_SYM(resolve_icall, "il2cpp_resolve_icall");
  LOAD_SYM(array_new, "il2cpp_array_new");
  LOAD_SYM(array_length, "il2cpp_array_length");
  LOAD_SYM(array_object_header_size, "il2cpp_array_object_header_size");
  LOAD_SYM(gchandle_new, "il2cpp_gchandle_new");
  LOAD_SYM(gchandle_new_weakref, "il2cpp_gchandle_new_weakref");
  LOAD_SYM(gchandle_get_target, "il2cpp_gchandle_get_target");
  LOAD_SYM(gchandle_free, "il2cpp_gchandle_free");
#undef LOAD_SYM

  if (!g_api.domain_get || !g_api.domain_get_assemblies || !g_api.assembly_get_image ||
      !g_api.image_get_name || !g_api.class_from_name || !g_api.resolve_icall ||
      !g_api.runtime_invoke || !g_api.object_unbox || !g_api.field_get_value) {
    return false;
  }

  void* domain = g_api.domain_get();
  if (!domain) return false;
  size_t count = 0;
  const void** list = g_api.domain_get_assemblies(domain, &count);
  if (!list || count == 0) return false;

  for (size_t i = 0; i < count; ++i) {
    void* img = g_api.assembly_get_image(list[i]);
    const char* name = img ? g_api.image_get_name(img) : nullptr;
    if (!name) continue;
    if (std::strcmp(name, "UnityEngine.CoreModule.dll") == 0) g_api.img_core = img;
    else if (std::strcmp(name, "UnityEngine.UI.dll") == 0) g_api.img_ui = img;
    else if (std::strcmp(name, "Assembly-CSharp.dll") == 0) g_api.img_game = img;
  }
  if (!g_api.img_core || !g_api.img_game) return false;

  g_api.icall_get_active_scene = reinterpret_cast<decltype(g_api.icall_get_active_scene)>(
      g_api.resolve_icall("UnityEngine.SceneManagement.SceneManager::GetActiveScene_Injected(UnityEngine.SceneManagement.Scene&)"));
  g_api.icall_scene_build_index = reinterpret_cast<decltype(g_api.icall_scene_build_index)>(
      g_api.resolve_icall("UnityEngine.SceneManagement.Scene::GetBuildIndexInternal(System.Int32)"));
  g_api.icall_scene_path = reinterpret_cast<decltype(g_api.icall_scene_path)>(
      g_api.resolve_icall("UnityEngine.SceneManagement.Scene::GetPathInternal(System.Int32)"));
  g_api.icall_find_objects = reinterpret_cast<decltype(g_api.icall_find_objects)>(
      g_api.resolve_icall("UnityEngine.Object::FindObjectsOfType(System.Type,System.Boolean)"));
  g_api.icall_screen_w = reinterpret_cast<decltype(g_api.icall_screen_w)>(
      g_api.resolve_icall("UnityEngine.Screen::get_width"));
  g_api.icall_screen_h = reinterpret_cast<decltype(g_api.icall_screen_h)>(
      g_api.resolve_icall("UnityEngine.Screen::get_height"));

  if (!g_api.icall_get_active_scene || !g_api.icall_scene_build_index ||
      !g_api.icall_scene_path || !g_api.icall_find_objects) {
    return false;
  }

  g_api.klass_vector3 = g_api.class_from_name(g_api.img_core, "UnityEngine", "Vector3");
  g_api.klass_component = g_api.class_from_name(g_api.img_core, "UnityEngine", "Component");
  g_api.klass_behaviour = g_api.class_from_name(g_api.img_core, "UnityEngine", "Behaviour");
  g_api.klass_gameobject = g_api.class_from_name(g_api.img_core, "UnityEngine", "GameObject");
  g_api.klass_recttransform = g_api.class_from_name(g_api.img_core, "UnityEngine", "RectTransform");

  for (size_t i = 0; i < count; ++i) {
    void* img = g_api.assembly_get_image(list[i]);
    if (!img) continue;
    if (!g_api.klass_canvas) {
      g_api.klass_canvas = g_api.class_from_name(img, "UnityEngine", "Canvas");
    }
    if (!g_api.klass_rectutility) {
      g_api.klass_rectutility = g_api.class_from_name(img, "UnityEngine", "RectTransformUtility");
    }
    if (!g_api.klass_button) {
      g_api.klass_button = g_api.class_from_name(img, "UnityEngine.UI", "Button");
    }
  }

  if (g_api.klass_component) {
    g_api.m_comp_get_gameobject = g_api.class_get_method_from_name(g_api.klass_component, "get_gameObject", 0);
    g_api.m_comp_get_transform = g_api.class_get_method_from_name(g_api.klass_component, "get_transform", 0);
  }
  if (g_api.klass_behaviour) {
    g_api.m_beh_get_active_enabled = g_api.class_get_method_from_name(g_api.klass_behaviour, "get_isActiveAndEnabled", 0);
  }
  if (g_api.klass_gameobject) {
    g_api.m_go_get_active_hier = g_api.class_get_method_from_name(g_api.klass_gameobject, "get_activeInHierarchy", 0);
    g_api.m_go_get_component = g_api.class_get_method_from_name(g_api.klass_gameobject, "GetComponent", 1);
  }
  if (g_api.klass_recttransform) {
    g_api.m_rt_get_world_corners = g_api.class_get_method_from_name(g_api.klass_recttransform, "GetWorldCorners", 1);
  }
  if (g_api.klass_rectutility) {
    g_api.m_rtutil_world_to_screen = g_api.class_get_method_from_name(g_api.klass_rectutility, "WorldToScreenPoint", 2);
  }
  if (g_api.klass_canvas) {
    g_api.m_canvas_get_render_mode = g_api.class_get_method_from_name(g_api.klass_canvas, "get_renderMode", 0);
    g_api.m_canvas_get_world_camera = g_api.class_get_method_from_name(g_api.klass_canvas, "get_worldCamera", 0);
    g_api.type_canvas = GetTypeObject(g_api.klass_canvas);
  }
  if (g_api.klass_button) {
    g_api.m_button_press = g_api.class_get_method_from_name(g_api.klass_button, "Press", 0);
    g_api.type_button = GetTypeObject(g_api.klass_button);
  }

  g_api.klass_score = g_api.class_from_name(g_api.img_game, "", "ScoreControl");
  if (g_api.klass_score) {
    g_api.f_score_perfect = g_api.class_get_field_from_name(g_api.klass_score, "perfect");
    g_api.f_score_good = g_api.class_get_field_from_name(g_api.klass_score, "good");
    g_api.f_score_bad = g_api.class_get_field_from_name(g_api.klass_score, "bad");
    g_api.f_score_miss = g_api.class_get_field_from_name(g_api.klass_score, "miss");
    g_api.f_score_combo = g_api.class_get_field_from_name(g_api.klass_score, "_combo");
    g_api.f_score_maxcombo = g_api.class_get_field_from_name(g_api.klass_score, "maxcombo");
    g_api.f_score_score = g_api.class_get_field_from_name(g_api.klass_score, "_score");
    g_api.f_score_percent = g_api.class_get_field_from_name(g_api.klass_score, "_percent");
    g_api.f_score_text = g_api.class_get_field_from_name(g_api.klass_score, "score");
    g_api.type_score = GetTypeObject(g_api.klass_score);
  }

  g_api.klass_progress = g_api.class_from_name(g_api.img_game, "", "ProgressControl");
  if (g_api.klass_progress) {
    g_api.f_prog_is_playing = g_api.class_get_field_from_name(g_api.klass_progress, "isPlaying");
    g_api.f_prog_score_ctrl = g_api.class_get_field_from_name(g_api.klass_progress, "scoreControl");
    g_api.f_prog_game_canvas = g_api.class_get_field_from_name(g_api.klass_progress, "gameCanvas");
    g_api.m_prog_on_app_pause = g_api.class_get_method_from_name(g_api.klass_progress, "OnApplicationPause", 1);
    g_api.type_progress = GetTypeObject(g_api.klass_progress);
  }

  g_api.klass_pause = g_api.class_from_name(g_api.img_game, "", "Pause");
  g_api.type_pause = GetTypeObject(g_api.klass_pause);

  g_api.klass_judge = g_api.class_from_name(g_api.img_game, "", "JudgeControl");
  if (g_api.klass_judge) {
    g_api.f_judge_retry_btn = g_api.class_get_field_from_name(g_api.klass_judge, "retryButton");
    g_api.type_judge = GetTypeObject(g_api.klass_judge);
  }

  g_api.klass_collections = g_api.class_from_name(g_api.img_game, "", "CollectionsControl");
  g_api.type_collections = GetTypeObject(g_api.klass_collections);

  g_api.klass_chapter_sel = g_api.class_from_name(g_api.img_game, "", "ChapterSelector");
  g_api.type_chapter_sel = GetTypeObject(g_api.klass_chapter_sel);

  g_api.klass_setting = g_api.class_from_name(g_api.img_game, "", "Setting");
  if (g_api.klass_setting) {
    g_api.f_setting_license_bg = g_api.class_get_field_from_name(g_api.klass_setting, "licensePageBackground");
    g_api.m_setting_close_license = g_api.class_get_method_from_name(g_api.klass_setting, "CloseLicensePage", 0);
  }

  struct ControllerDef { const char* ns; const char* name; };
  const ControllerDef kBackDefs[] = {
      {"", "SongSelector"},
      {"", "Setting"},
      {"", "AboutUs"},
      {"", "LevelOverControl"},
      {"", "SaturnOSControl"},
      {"", "Chapter8SelectMusicControl"},
      {"Phigros2.Chapter9", "Chapter9Phase1Control"},
      {"Phigros2.Chapter9.Scripts", "Chapter9Phase2Control"},
      {"", "C9AfterDeductionControl"},
      {"", "FixAudioControl"},
  };
  for (const auto& def : kBackDefs) {
    void* k = g_api.class_from_name(g_api.img_game, def.ns, def.name);
    if (!k) continue;
    void* t = GetTypeObject(k);
    void* m = g_api.class_get_method_from_name(k, "Back", 0);
    if (t && m) {
      g_api.back_controllers.push_back({def.name, k, t, m});
    }
  }

  g_api.ready = true;
  return true;
}

bool InvokeBool0(void* method, void* instance, bool fallback = false) {
  if (!method || !instance) return fallback;
  void* exc = nullptr;
  void* res = g_api.runtime_invoke(method, instance, nullptr, &exc);
  if (exc || !res) return fallback;
  uint8_t* p = static_cast<uint8_t*>(g_api.object_unbox(res));
  return p ? (*p != 0) : fallback;
}

void* FindFirstActive(void* sys_type, bool require_behaviour_enabled = true) {
  if (!sys_type || !g_api.icall_find_objects || !g_api.array_length ||
      !g_api.array_object_header_size) {
    return nullptr;
  }
  void* arr = g_api.icall_find_objects(sys_type, 0 /*inactive=false*/);
  if (!arr) return nullptr;
  const uint32_t len = g_api.array_length(arr);
  if (len == 0) return nullptr;
  auto* elems = reinterpret_cast<void**>(
      static_cast<uint8_t*>(arr) + g_api.array_object_header_size());
  for (uint32_t i = 0; i < len; ++i) {
    void* obj = elems[i];
    if (!obj) continue;
    if (require_behaviour_enabled && g_api.m_beh_get_active_enabled) {
      if (!InvokeBool0(g_api.m_beh_get_active_enabled, obj, true)) continue;
    }
    return obj;
  }
  return nullptr;
}

bool GameObjectActive(void* go) {
  if (!go || !g_api.m_go_get_active_hier) return false;
  return InvokeBool0(g_api.m_go_get_active_hier, go, false);
}

void* ValidWeakOrNull(uint32_t handle) {
  if (!handle || !g_api.gchandle_get_target) return nullptr;
  void* obj = g_api.gchandle_get_target(handle);
  if (!obj) return nullptr;
  if (g_api.m_beh_get_active_enabled && !InvokeBool0(g_api.m_beh_get_active_enabled, obj, true)) {
    return nullptr;
  }
  return obj;
}

void SetWeak(uint32_t* slot, void* obj) {
  if (*slot && g_api.gchandle_free) {
    g_api.gchandle_free(*slot);
    *slot = 0;
  }
  if (obj && g_api.gchandle_new_weakref) {
    *slot = g_api.gchandle_new_weakref(obj, false);
  }
}

void ExtractSceneName(void* il2cpp_str, char* out, size_t cap) {
  if (!out || cap == 0) return;
  out[0] = '\0';
  if (!il2cpp_str || !g_api.string_length || !g_api.string_chars) return;
  const int len = g_api.string_length(il2cpp_str);
  const char16_t* chars = g_api.string_chars(il2cpp_str);
  if (len <= 0 || !chars) return;

  // Scene::GetPathInternal returns e.g. "Assets/Phigros2/Level/Level.unity".
  // Keep the raw scene filename token (e.g. "Level") so it displays cleanly
  // in the Perf HUD without truncation.
  int start = 0;
  for (int i = 0; i < len; ++i) {
    if (chars[i] == u'/') start = i + 1;
  }
  int end = len;
  static constexpr char16_t kExt[] = u".unity";
  if (end - start > 6) {
    bool match = true;
    for (int k = 0; k < 6; ++k) {
      if (chars[end - 6 + k] != kExt[k]) { match = false; break; }
    }
    if (match) end -= 6;
  }
  size_t w = 0;
  for (int i = start; i < end && w + 1 < cap; ++i) {
    const char16_t c = chars[i];
    out[w++] = (c >= 0x20 && c < 0x7f) ? static_cast<char>(c) : '?';
  }
  out[w] = '\0';
}

bool TryReadScoreRect(void* score_ctrl, void* prog_ctrl, PhxGameTelemetry* out) {
  if (!score_ctrl || !g_api.f_score_text || !g_api.m_comp_get_transform ||
      !g_api.m_rt_get_world_corners || !g_api.klass_vector3 ||
      !g_api.array_new || !g_api.array_object_header_size ||
      !g_api.icall_screen_w || !g_api.icall_screen_h) {
    return false;
  }
  const int32_t sw = g_api.icall_screen_w();
  const int32_t sh = g_api.icall_screen_h();
  if (sw <= 0 || sh <= 0) return false;

  void* text_comp = nullptr;
  g_api.field_get_value(score_ctrl, g_api.f_score_text, &text_comp);
  if (!text_comp) return false;

  void* exc = nullptr;
  void* tr = g_api.runtime_invoke(g_api.m_comp_get_transform, text_comp, nullptr, &exc);
  if (exc || !tr) return false;

  struct Vec3 { float x, y, z; };
  void* arr = g_api.array_new(g_api.klass_vector3, 4);
  if (!arr) return false;
  void* args[1] = {arr};
  g_api.runtime_invoke(g_api.m_rt_get_world_corners, tr, args, &exc);
  if (exc) return false;

  auto* corners = reinterpret_cast<Vec3*>(
      static_cast<uint8_t*>(arr) + g_api.array_object_header_size());
  // corners[0]=bottom-left, [1]=top-left, [2]=top-right, [3]=bottom-right
  void* cam = nullptr;
  bool overlay_canvas = true;
  if (prog_ctrl && g_api.f_prog_game_canvas && g_api.m_go_get_component && g_api.type_canvas) {
    void* canvas_go = nullptr;
    g_api.field_get_value(prog_ctrl, g_api.f_prog_game_canvas, &canvas_go);
    if (canvas_go) {
      void* gargs[1] = {g_api.type_canvas};
      void* canvas = g_api.runtime_invoke(g_api.m_go_get_component, canvas_go, gargs, &exc);
      if (!exc && canvas) {
        if (g_api.m_canvas_get_render_mode) {
          void* rm = g_api.runtime_invoke(g_api.m_canvas_get_render_mode, canvas, nullptr, &exc);
          if (!exc && rm) {
            const int mode = *static_cast<int*>(g_api.object_unbox(rm));
            overlay_canvas = (mode == 0);
          }
        }
        if (!overlay_canvas && g_api.m_canvas_get_world_camera) {
          cam = g_api.runtime_invoke(g_api.m_canvas_get_world_camera, canvas, nullptr, &exc);
          if (exc) cam = nullptr;
        }
      }
    }
  }

  struct Vec2 { float x, y; };
  auto to_screen = [&](const Vec3& wp, Vec2* sp) -> bool {
    if (overlay_canvas || !cam || !g_api.m_rtutil_world_to_screen) {
      sp->x = wp.x;
      sp->y = wp.y;
      return true;
    }
    Vec3 tmp = wp;
    void* wargs[2] = {cam, &tmp};
    void* boxed = g_api.runtime_invoke(g_api.m_rtutil_world_to_screen, nullptr, wargs, &exc);
    if (exc || !boxed) return false;
    *sp = *static_cast<Vec2*>(g_api.object_unbox(boxed));
    return true;
  };

  Vec2 bl{}, tr_pt{};
  if (!to_screen(corners[0], &bl) || !to_screen(corners[2], &tr_pt)) return false;

  // Convert Unity bottom-left screen pixels -> normalized top-left [0..1].
  const float right_x = std::clamp(tr_pt.x / static_cast<float>(sw), 0.1f, 1.0f);
  const float top_y = std::clamp(1.0f - (tr_pt.y / static_cast<float>(sh)), 0.0f, 0.95f);
  const float bot_y = std::clamp(1.0f - (bl.y / static_cast<float>(sh)), 0.01f, 0.98f);
  const float h = bot_y - top_y;
  if (h <= 0.005f || h > 0.25f) return false;

  out->has_score_rect = 1;
  out->score_right_x = right_x;
  out->score_bottom_y = bot_y;
  out->score_height = h;
  return true;
}

bool TryPressButtonGo(void* go) {
  if (!go || !GameObjectActive(go) || !g_api.m_go_get_component || !g_api.type_button ||
      !g_api.m_button_press) {
    return false;
  }
  void* exc = nullptr;
  void* args[1] = {g_api.type_button};
  void* btn = g_api.runtime_invoke(g_api.m_go_get_component, go, args, &exc);
  if (exc || !btn) return false;
  g_api.runtime_invoke(g_api.m_button_press, btn, nullptr, &exc);
  return exc == nullptr;
}

bool ExecutePauseAction(void* prog_ctrl, const PhxGameTelemetry& cur) {
  if (!cur.in_level) return false;
  if (!cur.is_paused && prog_ctrl && g_api.m_prog_on_app_pause) {
    uint8_t paused = 1;
    void* args[1] = {&paused};
    void* exc = nullptr;
    g_api.runtime_invoke(g_api.m_prog_on_app_pause, prog_ctrl, args, &exc);
    if (!exc) return true;
  }
  // Fallback: double-tap top-left pause area across frames in game coordinates.
  if (!cur.is_paused) {
    ScheduleSyntheticTaps(0.045f, 0.065f, 2);
    return true;
  }
  return false;
}

bool TryTriggerDirectRetry() {
  void* judge = ValidWeakOrNull(g_weak_judge);
  if (!judge && g_api.type_judge) {
    judge = FindFirstActive(g_api.type_judge);
    if (judge) SetWeak(&g_weak_judge, judge);
  }
  if (judge && g_api.f_judge_retry_btn) {
    void* retry_go = nullptr;
    g_api.field_get_value(judge, g_api.f_judge_retry_btn, &retry_go);
    if (TryPressButtonGo(retry_go)) return true;
  }
  return false;
}

void ExecuteBackAction(const PhxGameTelemetry& cur) {
  if (cur.in_level || cur.in_collections || cur.in_chapter_sel) return;

  // Special case: Setting scene may have license popup open; close popup first.
  for (const auto& bc : g_api.back_controllers) {
    void* inst = FindFirstActive(bc.type_obj);
    if (!inst) continue;
    if (std::strcmp(bc.name, "Setting") == 0 && g_api.f_setting_license_bg &&
        g_api.m_setting_close_license) {
      void* lic_bg = nullptr;
      g_api.field_get_value(inst, g_api.f_setting_license_bg, &lic_bg);
      if (GameObjectActive(lic_bg)) {
        void* exc = nullptr;
        g_api.runtime_invoke(g_api.m_setting_close_license, inst, nullptr, &exc);
        if (!exc) return;
      }
    }
    void* exc = nullptr;
    g_api.runtime_invoke(bc.m_back, inst, nullptr, &exc);
    if (!exc) return;
  }

  // Fallback: tap standard top-left back button across frames.
  ScheduleSyntheticTaps(0.035f, 0.060f, 1);
}

}  // namespace

extern "C" void ReaPollGameState(uint64_t frame) {
  const int64_t now = MonoNs();
  TickScheduledTaps(now);
  if (g_retry_stage == 0 && !g_tap.active && g_last_poll_ns != 0 &&
      (now - g_last_poll_ns) < 40000000LL) {
    return;
  }
  g_last_poll_ns = now;

  PhxGameTelemetry report{};
  report.size = sizeof(PhxGameTelemetry);
  report.build_index = -1;
  report.ack_action_seq = g_last_action_seq;

  void* prog_ctrl = nullptr;
  void* score_ctrl = nullptr;

  if (EnsureApi()) {
    int32_t scene_handle = 0;
    g_api.icall_get_active_scene(&scene_handle);
    if (scene_handle != g_cached_scene_handle) {
      ClearWeakRefs();
      g_cached_scene_handle = scene_handle;
      g_retry_stage = 0;
    }

    if (scene_handle != 0) {
      report.build_index = g_api.icall_scene_build_index(scene_handle);
      void* path_str = g_api.icall_scene_path(scene_handle);
      ExtractSceneName(path_str, report.scene_name, sizeof(report.scene_name));
    }

    report.in_level =
        (report.build_index == 12 || std::strcmp(report.scene_name, "Level") == 0) ? 1 : 0;

    if (report.in_level) {
      prog_ctrl = ValidWeakOrNull(g_weak_progress);
      score_ctrl = ValidWeakOrNull(g_weak_score);
      if ((!prog_ctrl || !score_ctrl) && (now - g_last_find_ns >= 250000000LL || g_last_find_ns == 0)) {
        g_last_find_ns = now;
        if (!prog_ctrl && g_api.type_progress) {
          prog_ctrl = FindFirstActive(g_api.type_progress);
          if (prog_ctrl) SetWeak(&g_weak_progress, prog_ctrl);
        }
        if (prog_ctrl && !score_ctrl && g_api.f_prog_score_ctrl) {
          g_api.field_get_value(prog_ctrl, g_api.f_prog_score_ctrl, &score_ctrl);
          if (score_ctrl) SetWeak(&g_weak_score, score_ctrl);
        }
        if (!score_ctrl && g_api.type_score) {
          score_ctrl = FindFirstActive(g_api.type_score);
          if (score_ctrl) SetWeak(&g_weak_score, score_ctrl);
        }
      }

      if (prog_ctrl && g_api.f_prog_is_playing) {
        uint8_t playing = 0;
        g_api.field_get_value(prog_ctrl, g_api.f_prog_is_playing, &playing);
        report.is_playing = playing ? 1 : 0;
      }
      if (g_api.type_pause) {
        report.is_paused = FindFirstActive(g_api.type_pause) ? 1 : 0;
      }
      if (score_ctrl) {
        if (g_api.f_score_perfect) g_api.field_get_value(score_ctrl, g_api.f_score_perfect, &report.perfect);
        if (g_api.f_score_good) g_api.field_get_value(score_ctrl, g_api.f_score_good, &report.good);
        if (g_api.f_score_bad) g_api.field_get_value(score_ctrl, g_api.f_score_bad, &report.bad);
        if (g_api.f_score_miss) g_api.field_get_value(score_ctrl, g_api.f_score_miss, &report.miss);
        if (g_api.f_score_combo) g_api.field_get_value(score_ctrl, g_api.f_score_combo, &report.combo);
        if (g_api.f_score_maxcombo) g_api.field_get_value(score_ctrl, g_api.f_score_maxcombo, &report.max_combo);
        if (g_api.f_score_score) g_api.field_get_value(score_ctrl, g_api.f_score_score, &report.score);
        if (g_api.f_score_percent) g_api.field_get_value(score_ctrl, g_api.f_score_percent, &report.percent);
        TryReadScoreRect(score_ctrl, prog_ctrl, &report);
      }
    } else {
      if (g_api.type_collections && FindFirstActive(g_api.type_collections)) {
        report.in_collections = 1;
      }
      if (report.build_index == 6 || std::strcmp(report.scene_name, "ChapterSelector") == 0) {
        report.in_chapter_sel = 1;
      }
    }
  } else {
    (void)frame;
  }

  g_last_report = report;

  const uint64_t packed = phx_hc1(PHX_HC_GAME_TELEMETRY, reinterpret_cast<uint64_t>(&report));
  const uint32_t seq = static_cast<uint32_t>(packed >> 32);
  const uint32_t action = static_cast<uint32_t>(packed & 0xffffffffu);
  if (seq != 0 && seq != g_last_action_seq) {
    g_last_action_seq = seq;
    if (action == PHX_GAME_ACTION_PAUSE) {
      ExecutePauseAction(prog_ctrl, report);
    } else if (action == PHX_GAME_ACTION_RETRY) {
      if (report.in_level) {
        if (!report.is_paused) {
          ExecutePauseAction(prog_ctrl, report);
          g_retry_stage = 1;
          g_retry_stage_ns = now;
        } else {
          if (!TryTriggerDirectRetry()) {
            ScheduleSyntheticTaps(0.50f, 0.50f, 1);
          }
        }
      }
    } else if (action == PHX_GAME_ACTION_BACK) {
      ExecuteBackAction(report);
    }
  }

  if (g_retry_stage == 1) {
    if (!report.in_level) {
      g_retry_stage = 0;
    } else if (report.is_paused || (now - g_retry_stage_ns) >= 180000000LL) {
      g_retry_stage = 0;
      if (!TryTriggerDirectRetry()) {
        ScheduleSyntheticTaps(0.50f, 0.50f, 1);
      }
    }
  }
}
