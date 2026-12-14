#include "video_menu.h"

#include "guest_memory.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging/macros.h>
#include <rex/ppc/context.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <toml++/toml.hpp>

#include <SDL3/SDL_video.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

constexpr uint32_t kOptionsVtable = 0x82162048u;
constexpr uint32_t kMenuListOffset = 688;
constexpr uint32_t kMenuSelectedRow = 648;
constexpr uint32_t kMenuItemSize = 128;
constexpr uint32_t kMenuItemLabelSize = 64;
constexpr uint32_t kMenuItemStateFunction = 68;
constexpr uint32_t kMenuItemType = 92;
constexpr uint32_t kMenuItemTarget = 120;
constexpr uint32_t kMenuItemValue = 124;
constexpr uint32_t kMenuItemTypeList = 1;
constexpr uint32_t kAlwaysVisibleState = 0x82374AA8u;
constexpr uint32_t kSubtitlesValue = 0x82B5DCD8u;
constexpr uint32_t kOnLabel = 0x8215DE3Cu;
constexpr uint32_t kOffLabel = 0x8215DE28u;
constexpr uint32_t kCountFunction = 0x823D1948u;
constexpr uint32_t kLabelFunction = 0x823D1A50u;
constexpr uint32_t kSetFunction = 0x823D1A68u;
constexpr uint32_t kGetFunction = 0x823D1A90u;
constexpr uint32_t kInputBack = 0xB;
constexpr uint32_t kInputLeft = 6;
constexpr uint32_t kInputRight = 7;
constexpr char kVideoCalibrationLabel[] = "$options_menu_video_calibration";
constexpr char kVideoLabel[] = "Video";
constexpr uint32_t kObjectStride = 16;
constexpr uint32_t kMaxSettings = 24;
constexpr int kVisibleOptions = 6;  // options of a row that fit on the screen
constexpr char kEnhancementsLabel[] = "HDR and DLSS";

using Item = std::array<uint8_t, kMenuItemSize>;

struct Option {
  std::string text;
  uint32_t guest_text = 0;
};

struct Setting {
  std::string label;
  std::vector<Option> options;
  std::function<int()> current;
  std::function<void(int)> apply;
  int selected = 0;

  // The menu draws a row's options side by side and never scrolls it, so it only
  // gets to see the ones around the selected option.
  int Visible() const { return std::min(int(options.size()), kVisibleOptions); }
  int First() const {
    return std::clamp(selected - kVisibleOptions / 2, 0, int(options.size()) - Visible());
  }
};

struct Display {
  int width = 1920;
  int height = 1080;
  int refresh = 60;
};

std::recursive_mutex g_mutex;
std::filesystem::path g_config_path;
video_menu::Handlers g_handlers;
std::vector<Setting> g_settings;
uint32_t g_enhancements = 0;  // first setting of the HDR and DLSS page
uint32_t g_block = 0;
uint32_t g_objects = 0;
uint32_t g_marker = 0;  // targets of the Video entry and, 4 further, the HDR and DLSS one
std::unordered_map<uint32_t, std::vector<Item>> g_normal_lists;
std::set<uint32_t> g_video_screens;

Display QueryDisplay() {
  Display d;
#ifdef _WIN32
  // Not from SDL: the window belongs to rexruntime's copy, and this one has no
  // video subsystem running.
  DEVMODEW mode = {};
  mode.dmSize = sizeof(mode);
  if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) && mode.dmPelsWidth &&
      mode.dmPelsHeight) {
    d.width = int(mode.dmPelsWidth);
    d.height = int(mode.dmPelsHeight);
    if (mode.dmDisplayFrequency > 1) d.refresh = int(mode.dmDisplayFrequency);
  }
#else
  if (const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay())) {
    if (mode->w > 0 && mode->h > 0) {
      d.width = mode->w;
      d.height = mode->h;
    }
    if (mode->refresh_rate > 1.0f) d.refresh = int(std::lround(mode->refresh_rate));
  }
#endif
  return d;
}

std::string Resolution(int w, int h) { return std::to_string(w) + "x" + std::to_string(h); }

bool ParseResolution(const std::string& text, int& w, int& h) {
  return std::sscanf(text.c_str(), "%dx%d", &w, &h) == 2 && w >= 320 && h >= 320;
}

void RunOnUiThread(std::function<void()> fn) {
  if (g_handlers.run_on_ui_thread) {
    g_handlers.run_on_ui_thread(std::move(fn));
  } else {
    fn();
  }
}

void SetCvar(const char* name, std::string value) {
  RunOnUiThread([name, value = std::move(value)] { rex::cvar::SetFlagByName(name, value); });
}

void Save(const std::function<void(toml::table&)>& edit) {
  if (g_config_path.empty()) return;
  toml::table table;
  {
    std::ifstream in(g_config_path, std::ios::binary);
    if (in) {
      try {
        table = toml::parse(in);
      } catch (const toml::parse_error& e) {
        REXLOG_WARN("VIDEO: could not read the config to save settings: {}", e.what());
        return;
      }
    }
  }
  edit(table);
  std::ofstream out(g_config_path, std::ios::binary | std::ios::trunc);
  if (!out) {
    REXLOG_WARN("VIDEO: could not write the config");
    return;
  }
  out << table << '\n';
}

Setting OnOff(std::string label, std::function<bool()> get, std::function<void(bool)> set) {
  Setting s;
  s.label = std::move(label);
  s.options = {{"", kOffLabel}, {"", kOnLabel}};
  s.current = [get] { return get() ? 1 : 0; };
  s.apply = [set](int i) { set(i == 1); };
  return s;
}

int Nearest(const std::vector<double>& values, double value) {
  int best = 0;
  for (int i = 1; i < int(values.size()); ++i) {
    if (std::abs(values[i] - value) < std::abs(values[best] - value)) best = i;
  }
  return best;
}

// A brightness in nits, stepped like a slider.
Setting Nits(std::string label, const char* cvar, const char* launcher_key,
             std::vector<double> values) {
  Setting s;
  s.label = std::move(label);
  for (double value : values) s.options.push_back({std::to_string(int(value)) + " nits"});
  s.current = [cvar, values] { return Nearest(values, rex::cvar::Query<double>(cvar)); };
  s.apply = [cvar, launcher_key, values](int i) {
    const int value = int(values[i]);
    SetCvar(cvar, std::to_string(value));
    Save([&](toml::table& t) {
      t.insert_or_assign(cvar, double(value));
      t.insert_or_assign(launcher_key, int64_t(value));
    });
  };
  return s;
}

std::vector<double> Steps(int first, int last, int step) {
  std::vector<double> values;
  for (int v = first; v <= last; v += step) values.push_back(v);
  return values;
}

void BuildSettings() {
  const Display display = QueryDisplay();

  {
    Setting s;
    s.label = "Resolution";
    std::vector<std::pair<int, int>> sizes = {{display.width, display.height}};
    const int common[][2] = {{1280, 720},  {1600, 900},  {1920, 1080}, {2560, 1440}, {3840, 2160},
                             {1440, 1080}, {1600, 1200}, {1920, 1440}, {1920, 1200}, {2560, 1600},
                             {2560, 1080}, {3440, 1440}, {5120, 2160}, {3840, 1080}, {5120, 1440},
                             {7680, 2160}, {6144, 3456}, {7680, 4320}};
    for (const auto& c : common) {
      if (std::find(sizes.begin(), sizes.end(), std::make_pair(c[0], c[1])) == sizes.end()) {
        sizes.emplace_back(c[0], c[1]);
      }
    }
    // One set in the config or on the command line.
    if (int w = 0, h = 0;
        ParseResolution(rex::cvar::Query<std::string>("dante_resolution"), w, h) &&
        std::find(sizes.begin(), sizes.end(), std::make_pair(w, h)) == sizes.end()) {
      sizes.emplace_back(w, h);
    }
    for (const auto& [w, h] : sizes) s.options.push_back({Resolution(w, h)});
    s.current = [sizes] {
      int w = 0, h = 0;
      if (!ParseResolution(rex::cvar::Query<std::string>("dante_resolution"), w, h)) return 0;
      for (int i = 0; i < int(sizes.size()); ++i) {
        if (sizes[i].first == w && sizes[i].second == h) return i;
      }
      return 0;
    };
    s.apply = [sizes](int i) {
      std::string value = Resolution(sizes[i].first, sizes[i].second);
      SetCvar("dante_resolution", value);
      Save([&](toml::table& t) {
        t.insert_or_assign("dante_resolution", value);
        t.insert_or_assign("render_resolution", value);
      });
    };
    g_settings.push_back(std::move(s));
  }

  {
    Setting s;
    s.label = "Aspect Ratio";
    const std::vector<std::pair<std::string, double>> aspects = {
        {"Auto", 0.0},        {"4:3", 4.0 / 3.0},   {"16:10", 1.6},
        {"16:9", 16.0 / 9.0}, {"21:9", 64.0 / 27.0}, {"32:9", 32.0 / 9.0}};
    std::vector<double> values;
    for (const auto& [name, value] : aspects) {
      s.options.push_back({name});
      values.push_back(value);
    }
    s.current = [values] {
      return Nearest(values, rex::cvar::Query<double>("ultrawide_target_aspect"));
    };
    s.apply = [aspects](int i) {
      char text[32];
      std::snprintf(text, sizeof(text), "%.4f", aspects[i].second);
      SetCvar("ultrawide_target_aspect", text);
      Save([&](toml::table& t) {
        t.insert_or_assign("aspect", i == 0 ? std::string("auto") : aspects[i].first);
        t.insert_or_assign("ultrawide_target_aspect",
                           std::round(aspects[i].second * 10000.0) / 10000.0);
      });
    };
    g_settings.push_back(std::move(s));
  }

  {
    Setting s;
    s.label = "Frame Rate";
    std::vector<double> rates;
    for (int rate : {60, 120, 180, 240}) {
      if (rate > 60 && rate > display.refresh + 1) break;
      rates.push_back(rate);
      s.options.push_back({std::to_string(rate) + " FPS"});
    }
    s.current = [rates] {
      return Nearest(rates, rex::cvar::Query<double>("video_mode_refresh_rate"));
    };
    s.apply = [rates](int i) {
      const int rate = int(rates[i]);
      SetCvar("video_mode_refresh_rate", std::to_string(rate));
      Save([&](toml::table& t) {
        t.insert_or_assign("video_mode_refresh_rate", int64_t(rate));
        t.insert_or_assign("frame_rate", int64_t(rate));
      });
    };
    g_settings.push_back(std::move(s));
  }

  {
    Setting s;
    s.label = "Shadow Quality";
    const std::vector<double> scales = {1, 2, 4};
    s.options = {{"Low"}, {"Medium"}, {"High"}};
    s.current = [scales] { return Nearest(scales, rex::cvar::Query<int32_t>("dante_shadow_scale")); };
    s.apply = [scales](int i) {
      const int scale = int(scales[i]);
      SetCvar("dante_shadow_scale", std::to_string(scale));
      Save([&](toml::table& t) {
        t.insert_or_assign("dante_shadow_scale", int64_t(scale));
        t.insert_or_assign("shadow_scale", int64_t(scale));
      });
    };
    g_settings.push_back(std::move(s));
  }

  {
    Setting s;
    s.label = "Texture Filtering";
    const std::vector<int> levels = {-1, 2, 3, 4, 5};
    s.options = {{"Default"}, {"2x"}, {"4x"}, {"8x"}, {"16x"}};
    s.current = [levels] {
      const int value = rex::cvar::Query<int32_t>("anisotropic_override");
      for (int i = 0; i < int(levels.size()); ++i) {
        if (levels[i] == value) return i;
      }
      return 0;
    };
    s.apply = [levels](int i) {
      SetCvar("anisotropic_override", std::to_string(levels[i]));
      Save([&](toml::table& t) { t.insert_or_assign("anisotropic_override", int64_t(levels[i])); });
    };
    g_settings.push_back(std::move(s));
  }

  g_settings.push_back(OnOff(
      "Anti-Aliasing (SMAA)", [] { return rex::cvar::Query<bool>("dante_smaa"); },
      [](bool on) {
        SetCvar("dante_smaa", on ? "true" : "false");
        Save([&](toml::table& t) {
          t.insert_or_assign("dante_smaa", on);
          t.insert_or_assign("smaa", on);
        });
      }));

  g_settings.push_back(OnOff(
      "Fullscreen", [] { return rex::cvar::Query<bool>("fullscreen"); },
      [](bool on) {
        SetCvar("fullscreen", on ? "true" : "false");
        Save([&](toml::table& t) { t.insert_or_assign("fullscreen", on); });
      }));

  g_settings.push_back(OnOff(
      "FPS Counter", [] { return rex::cvar::Query<bool>("show_fps_overlay"); },
      [](bool on) {
        RunOnUiThread([on] {
          rex::cvar::SetFlagByName("show_fps_overlay", on ? "true" : "false");
          if (g_handlers.set_fps_overlay) g_handlers.set_fps_overlay(on);
        });
        Save([&](toml::table& t) { t.insert_or_assign("show_fps_overlay", on); });
      }));

  g_enhancements = uint32_t(g_settings.size());
  {
    Setting s;
    s.label = "NVIDIA DLSS";
    s.options = {{"Off"},      {"DLAA"},        {"Quality"},
                 {"Balanced"}, {"Performance"}, {"Ultra Performance"}};
    s.current = [] { return int(rex::cvar::Query<int32_t>("dante_dlss")); };
    s.apply = [](int i) {
      SetCvar("dante_dlss", std::to_string(i));
      Save([&](toml::table& t) {
        t.insert_or_assign("dante_dlss", int64_t(i));
        t.insert_or_assign("dlss", int64_t(i));
      });
    };
    g_settings.push_back(std::move(s));
  }

  g_settings.push_back(OnOff(
      "DLSS 5 Neural Rendering", [] { return rex::cvar::Query<bool>("dante_dlss_nr"); },
      [](bool on) {
        SetCvar("dante_dlss_nr", on ? "true" : "false");
        Save([&](toml::table& t) {
          t.insert_or_assign("dante_dlss_nr", on);
          t.insert_or_assign("dlss_nr", on);
        });
      }));

  g_settings.push_back(OnOff(
      "HDR", [] { return rex::cvar::Query<bool>("dante_hdr"); },
      [](bool on) {
        SetCvar("dante_hdr", on ? "true" : "false");
        Save([&](toml::table& t) {
          t.insert_or_assign("dante_hdr", on);
          t.insert_or_assign("hdr", on);
        });
      }));
  {
    std::vector<double> peak = Steps(400, 1500, 50);
    for (double v : Steps(1600, 4000, 200)) peak.push_back(v);
    g_settings.push_back(
        Nits("HDR Peak Brightness", "dante_hdr_peak_nits", "hdr_peak_nits", std::move(peak)));
  }
  g_settings.push_back(Nits("HDR Paper White", "dante_hdr_paper_white_nits",
                            "hdr_paper_white_nits", Steps(80, 500, 10)));
  g_settings.push_back(
      Nits("HDR UI Brightness", "dante_hdr_ui_nits", "hdr_ui_nits", Steps(80, 500, 10)));
}

uint32_t GuestString(const std::string& text) {
  auto* memory = rex::system::kernel_memory();
  const uint32_t size = uint32_t(text.size() + 1 + 15) & ~15u;
  const uint32_t address = memory->SystemHeapAlloc(size);
  if (!address) return 0;
  auto* host = memory->TranslateVirtual<uint8_t*>(address);
  std::memset(host, 0, size);
  std::memcpy(host, text.data(), text.size());
  return address;
}

bool EnsureSetup() {
  if (g_block) return true;
  BuildSettings();
  if (g_settings.size() > kMaxSettings) g_settings.resize(kMaxSettings);
  auto* memory = rex::system::kernel_memory();
  g_block = memory->SystemHeapAlloc(16 + kMaxSettings * kObjectStride + 16);
  if (!g_block) {
    REXLOG_ERROR("VIDEO: could not allocate guest memory for the video menu");
    g_settings.clear();
    return false;
  }
  auto* base = memory->TranslateVirtual<uint8_t*>(0);
  guest::Store32(base, g_block + 0, kCountFunction);
  guest::Store32(base, g_block + 4, kLabelFunction);
  guest::Store32(base, g_block + 8, kSetFunction);
  guest::Store32(base, g_block + 12, kGetFunction);
  g_objects = g_block + 16;
  for (uint32_t i = 0; i < kMaxSettings; ++i) {
    guest::Store32(base, g_objects + i * kObjectStride, g_block);
  }
  g_marker = g_objects + kMaxSettings * kObjectStride;
  for (auto& setting : g_settings) {
    for (auto& option : setting.options) {
      if (!option.guest_text) option.guest_text = GuestString(option.text);
    }
  }
  return true;
}

Setting* SettingFor(uint32_t object) {
  if (!g_block || object < g_objects) return nullptr;
  const uint32_t offset = object - g_objects;
  if (offset % kObjectStride) return nullptr;
  const uint32_t index = offset / kObjectStride;
  return index < g_settings.size() ? &g_settings[index] : nullptr;
}

bool IsOptionsScreen(const uint8_t* base, uint32_t screen) {
  return guest::IsPlausibleAddress(screen) && guest::Load32(base, screen) == kOptionsVtable;
}

std::vector<Item> ReadList(const uint8_t* base, uint32_t screen) {
  const uint32_t list = screen + kMenuListOffset;
  const uint32_t items = guest::Load32(base, list);
  const uint32_t count = guest::Load32(base, list + 4);
  std::vector<Item> out(items ? count : 0);
  for (uint32_t i = 0; i < out.size(); ++i) {
    std::memcpy(out[i].data(), guest::Ptr(base, items + i * kMenuItemSize), kMenuItemSize);
  }
  return out;
}

void SetLabel(Item& item, const std::string& label) {
  std::memset(item.data(), 0, kMenuItemLabelSize);
  std::memcpy(item.data(), label.data(), std::min<size_t>(label.size(), kMenuItemLabelSize - 1));
}

void Put32(Item& item, uint32_t offset, uint32_t value) {
  value = __builtin_bswap32(value);
  std::memcpy(item.data() + offset, &value, 4);
}

uint32_t Get32(const Item& item, uint32_t offset) {
  uint32_t value;
  std::memcpy(&value, item.data() + offset, 4);
  return __builtin_bswap32(value);
}

}  // namespace

REX_EXTERN(sub_823E2140);
REX_EXTERN(sub_823CED48);
REX_EXTERN(sub_823D8BF8);

namespace {

void Rebuild(PPCContext& ctx, uint8_t* base, uint32_t screen, const std::vector<Item>& items,
             bool refresh) {
  const uint32_t stack = ctx.r1.u32;
  const uint32_t temp = (stack - 512) & ~15u;
  const uint32_t frame = temp - 128;
  const uint32_t list = screen + kMenuListOffset;
  guest::Store32(base, list + 4, 0);
  for (const auto& item : items) {
    std::memcpy(guest::Ptr(base, temp), item.data(), kMenuItemSize);
    ctx.r1.u32 = frame;
    guest::Store32(base, frame, stack);
    ctx.r3.u32 = list;
    ctx.r4.u32 = temp;
    sub_823E2140(ctx, base);
  }
  if (refresh) {
    ctx.r1.u32 = frame;
    guest::Store32(base, frame, stack);
    ctx.r3.u32 = screen;
    sub_823CED48(ctx, base);
    ctx.r1.u32 = frame;
    ctx.r3.u32 = screen;
    sub_823D8BF8(ctx, base);
  }
  ctx.r1.u32 = stack;
}

void EnterVideo(PPCContext& ctx, uint8_t* base, uint32_t screen, uint32_t first, uint32_t last) {
  auto normal = g_normal_lists.find(screen);
  if (normal == g_normal_lists.end() || !EnsureSetup()) return;
  const Item* templ = nullptr;
  for (const auto& item : normal->second) {
    if (Get32(item, kMenuItemValue) == kSubtitlesValue) templ = &item;
  }
  if (!templ) {
    REXLOG_WARN("VIDEO: no Subtitles entry to copy for the video menu");
    return;
  }
  std::vector<Item> items;
  for (uint32_t i = first; i < last; ++i) {
    auto& setting = g_settings[i];
    setting.selected = std::clamp(setting.current(), 0, int(setting.options.size()) - 1);
    Item item = *templ;
    SetLabel(item, setting.label);
    Put32(item, kMenuItemStateFunction, kAlwaysVisibleState);
    Put32(item, kMenuItemType, kMenuItemTypeList);
    Put32(item, kMenuItemTarget, 0);
    Put32(item, kMenuItemValue, g_objects + i * kObjectStride);
    items.push_back(item);
  }
  Rebuild(ctx, base, screen, items, true);
  g_video_screens.insert(screen);
  REXLOG_INFO("VIDEO: video settings opened ({} entries)", items.size());
}

void LeaveVideo(PPCContext& ctx, uint8_t* base, uint32_t screen, bool refresh) {
  g_video_screens.erase(screen);
  auto normal = g_normal_lists.find(screen);
  if (normal == g_normal_lists.end()) return;
  Rebuild(ctx, base, screen, normal->second, refresh);
}

}  // namespace

namespace video_menu {

void Configure(const std::filesystem::path& config_path, Handlers handlers) {
  std::lock_guard lock(g_mutex);
  g_config_path = config_path;
  g_handlers = std::move(handlers);
}

}  // namespace video_menu

REX_EXTERN(__imp__sub_823D1ED0);
REX_HOOK_RAW(sub_823D1ED0) {
  const uint32_t screen = ctx.r3.u32;
  __imp__sub_823D1ED0(ctx, base);
  if (!IsOptionsScreen(base, screen)) return;
  std::lock_guard lock(g_mutex);
  if (!EnsureSetup()) return;

  std::vector<Item> items = ReadList(base, screen);
  int calibration = -1;
  for (int i = 0; i < int(items.size()); ++i) {
    if (std::strncmp(reinterpret_cast<const char*>(items[i].data()), kVideoCalibrationLabel,
                     kMenuItemLabelSize) == 0) {
      calibration = i;
    }
  }
  if (calibration < 0) {
    REXLOG_WARN("VIDEO: no Video Calibration entry in the options menu");
    return;
  }
  Item video = items[calibration];
  SetLabel(video, kVideoLabel);
  Put32(video, kMenuItemTarget, g_marker);
  Item enhancements = items[calibration];
  SetLabel(enhancements, kEnhancementsLabel);
  Put32(enhancements, kMenuItemTarget, g_marker + 4);
  items.insert(items.begin() + calibration + 1, {video, enhancements});
  Rebuild(ctx, base, screen, items, false);
  g_normal_lists[screen] = std::move(items);
  g_video_screens.erase(screen);
  REXLOG_INFO("VIDEO: options menu {:08X} has a Video entry", screen);
}

REX_EXTERN(__imp__sub_823D8D70);
REX_HOOK_RAW(sub_823D8D70) {
  const uint32_t item = ctx.r4.u32;
  const uint32_t target = g_marker && guest::IsPlausibleAddress(item)
                              ? guest::Load32(base, item + kMenuItemTarget)
                              : 0;
  if (!target || (target != g_marker && target != g_marker + 4)) {
    __imp__sub_823D8D70(ctx, base);
    return;
  }
  std::lock_guard lock(g_mutex);
  if (target == g_marker) {
    EnterVideo(ctx, base, ctx.r3.u32, 0, g_enhancements);
  } else {
    EnterVideo(ctx, base, ctx.r3.u32, g_enhancements, uint32_t(g_settings.size()));
  }
  ctx.r3.u64 = 0;
}

REX_EXTERN(__imp__sub_823CEA28);
REX_HOOK_RAW(sub_823CEA28) {
  const uint32_t screen = ctx.r3.u32;
  if (ctx.r4.u32 == kInputBack) {
    std::lock_guard lock(g_mutex);
    if (g_video_screens.count(screen)) {
      LeaveVideo(ctx, base, screen, true);
      ctx.r3.u64 = 0;
      return;
    }
  }
  const bool changes_option = ctx.r4.u32 == kInputLeft || ctx.r4.u32 == kInputRight;
  __imp__sub_823CEA28(ctx, base);
  if (!changes_option) return;
  std::lock_guard lock(g_mutex);
  if (g_video_screens.count(screen)) {
    // The options shown move along with the selection: have the list read again.
    const uint64_t result = ctx.r3.u64;
    const uint32_t row = guest::Load32(base, screen + kMenuSelectedRow);
    const uint32_t scroll = guest::Load32(base, screen + kMenuSelectedRow + 4);
    ctx.r3.u32 = screen;
    sub_823CED48(ctx, base);
    guest::Store32(base, screen + kMenuSelectedRow, row);
    guest::Store32(base, screen + kMenuSelectedRow + 4, scroll);
    ctx.r3.u32 = screen;
    sub_823D8BF8(ctx, base);
    ctx.r3.u64 = result;
  }
}

REX_EXTERN(__imp__sub_823D1E90);
REX_HOOK_RAW(sub_823D1E90) {
  const uint32_t screen = ctx.r3.u32;
  {
    std::lock_guard lock(g_mutex);
    if (g_video_screens.count(screen)) {
      const uint64_t r4 = ctx.r4.u64, r5 = ctx.r5.u64;
      LeaveVideo(ctx, base, screen, false);
      ctx.r3.u32 = screen;
      ctx.r4.u64 = r4;
      ctx.r5.u64 = r5;
    }
  }
  __imp__sub_823D1E90(ctx, base);
}

REX_EXTERN(__imp__sub_823D1948);
REX_HOOK_RAW(sub_823D1948) {
  std::lock_guard lock(g_mutex);
  if (Setting* s = SettingFor(ctx.r3.u32)) {
    ctx.r3.u64 = uint32_t(s->Visible());
    return;
  }
  __imp__sub_823D1948(ctx, base);
}

REX_EXTERN(__imp__sub_823D1A50);
REX_HOOK_RAW(sub_823D1A50) {
  std::lock_guard lock(g_mutex);
  if (Setting* s = SettingFor(ctx.r3.u32)) {
    const uint32_t index = ctx.r4.u32 + uint32_t(s->First());
    ctx.r3.u64 = index < s->options.size() ? s->options[index].guest_text : 0;
    return;
  }
  __imp__sub_823D1A50(ctx, base);
}

REX_EXTERN(__imp__sub_823D1A68);
REX_HOOK_RAW(sub_823D1A68) {
  std::lock_guard lock(g_mutex);
  if (Setting* s = SettingFor(ctx.r3.u32)) {
    const uint32_t index = ctx.r4.u32 + uint32_t(s->First());
    if (ctx.r4.u32 < uint32_t(s->Visible()) && index < s->options.size() && int(index) != s->selected) {
      s->selected = int(index);
      REXLOG_INFO("VIDEO: {} -> {}", s->label,
                  s->options[index].text.empty() ? (index ? "On" : "Off")
                                                 : s->options[index].text);
      s->apply(int(index));
    }
    return;
  }
  __imp__sub_823D1A68(ctx, base);
}

REX_EXTERN(__imp__sub_823D1A90);
REX_HOOK_RAW(sub_823D1A90) {
  std::lock_guard lock(g_mutex);
  if (Setting* s = SettingFor(ctx.r3.u32)) {
    ctx.r3.u64 = uint32_t(s->selected - s->First());
    return;
  }
  __imp__sub_823D1A90(ctx, base);
}
