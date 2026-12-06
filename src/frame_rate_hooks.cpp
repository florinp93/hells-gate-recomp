// Frame-rate independence for the UI.
//
// The game runs its simulation at the video mode's refresh rate
// (video_mode_refresh_rate), with the time step derived from it. The UI does
// not: the APT (Flash) player is given a fixed time per update, and the screen
// logic (menus, HUD, minigames) counts updates, so above 60 fps the UI runs
// fast. All of it runs in one listener of the per-frame update message, the
// APT manager's handler; that handler is run at 60 Hz with the real time
// elapsed and the button presses since its last run. Refresh rates that are
// multiples of 60 keep the UI updates evenly spaced; other rates judder.

#include "guest_memory.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/ppc/context.h>

#include <rex/logging/macros.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>

namespace {

using namespace guest;

constexpr double kUiRate = 60.0;

// Per-frame update message (the struct sent by the UI step 0x8256E9D8); the
// handler runs the UI for the two message ids stored at these globals.
constexpr uint32_t kUpdateMessage = 0x82CC8930;
constexpr uint32_t kUiUpdateIds[2] = {0x82CC8974, 0x82CC8954};

// Game frame time in seconds (float).
constexpr uint32_t kGameFrameTime = 0x82CBEB60;

// Input manager pads: 4 records of 68 bytes from +60; buttons at +0, the
// previous frame's buttons at +2 (presses = buttons & ~previous).
constexpr uint32_t kPadsOffset = 60, kPadStride = 68, kPadCount = 4;

bool UiGated() { return rex::cvar::Query<double>("video_mode_refresh_rate") > kUiRate + 0.5; }

constexpr uint32_t kGameRate = 0x82C98758;
constexpr uint32_t kTicksPerFrame = 0x82C98750;
constexpr uint32_t kRateCopies[] = {0x829AB13C, 0x829AA83C, 0x82CBEB30};
constexpr uint32_t kFrameTimeConstants[] = {0x82CBEB2C, 0x82CBEC38};
constexpr uint32_t kHalfFrameTime = 0x82CBEC44;
constexpr uint32_t kFrameTimeMs = 0x82CB2A18;
constexpr uint32_t kFrameTime1200 = 0x82CBEC40;
constexpr uint32_t kIntegerRates[] = {0x829AA328, 0x829AA330};

void ApplyRefreshRate(uint8_t* base) {
  float current = LoadFloat(base, kGameRate);
  if (current <= 0.0f) return;
  float rate = float(std::clamp(rex::cvar::Query<double>("video_mode_refresh_rate"), 24.0, 240.0));
  if (std::abs(rate - current) < 0.01f) return;
  uint64_t ticks = Load64(base, kTicksPerFrame);
  Store64(base, kTicksPerFrame, uint64_t(double(ticks) * current / rate + 0.5));
  StoreFloat(base, kGameRate, rate);
  for (uint32_t address : kRateCopies) StoreFloat(base, address, rate);
  float frame_time = 1.0f / rate;
  for (uint32_t address : kFrameTimeConstants) StoreFloat(base, address, frame_time);
  StoreFloat(base, kHalfFrameTime, 1.0f / (rate * 2.0f));
  StoreFloat(base, kFrameTimeMs, frame_time * 1000.0f);
  StoreFloat(base, kFrameTime1200, frame_time * 1200.0f);
  for (uint32_t address : kIntegerRates) Store32(base, address, uint32_t(rate + 0.5f));
  REXLOG_INFO("FRAMERATE: game rate {} -> {}", current, rate);
}

// One UI update stream: runs once per 60 Hz real-time tick.
struct UiStream {
  int64_t last_tick = -1;
  float skipped_time = 0.0f;
  uint16_t buttons_at_last_run[kPadCount] = {};

  bool Due() {
    using Clock = std::chrono::steady_clock;
    static const Clock::time_point start = Clock::now();
    int64_t tick = int64_t(std::chrono::duration<double>(Clock::now() - start).count() * kUiRate);
    if (tick == last_tick) return false;
    last_tick = tick;
    return true;
  }
};

UiStream g_ui_streams[2];
uint32_t g_input_manager = 0;

}  // namespace

// Input manager update: remember the object for the pad records.
REX_EXTERN(__imp__sub_8252EDC0);
REX_HOOK_RAW(sub_8252EDC0) {
  g_input_manager = ctx.r3.u32;
  __imp__sub_8252EDC0(ctx, base);
}

// APT manager message handler (r4 = message).
REX_EXTERN(__imp__sub_82629450);
REX_HOOK_RAW(sub_82629450) {
  ApplyRefreshRate(base);
  int stream = -1;
  if (UiGated() && ctx.r4.u32 == kUpdateMessage) {
    uint32_t id = Load32(base, kUpdateMessage);
    for (int i = 0; i < 2; ++i) {
      if (id == Load32(base, kUiUpdateIds[i])) stream = i;
    }
  }
  if (stream < 0) {
    __imp__sub_82629450(ctx, base);
    return;
  }
  UiStream& s = g_ui_streams[stream];
  float frame_time = LoadFloat(base, kGameFrameTime);
  if (!s.Due()) {
    s.skipped_time += frame_time;
    return;
  }
  // Frame time and button presses since the last run.
  StoreFloat(base, kGameFrameTime, frame_time + s.skipped_time);
  s.skipped_time = 0.0f;
  uint16_t previous[kPadCount] = {};
  uint32_t pads = g_input_manager ? g_input_manager + kPadsOffset : 0;
  for (uint32_t i = 0; pads && i < kPadCount; ++i) {
    uint32_t pad = pads + i * kPadStride;
    previous[i] = Load16(base, pad + 2);
    Store16(base, pad + 2, s.buttons_at_last_run[i]);
  }
  __imp__sub_82629450(ctx, base);
  for (uint32_t i = 0; pads && i < kPadCount; ++i) {
    uint32_t pad = pads + i * kPadStride;
    s.buttons_at_last_run[i] = Load16(base, pad);
    Store16(base, pad + 2, previous[i]);
  }
  StoreFloat(base, kGameFrameTime, frame_time);
}
