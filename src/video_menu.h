#pragma once

#include <filesystem>
#include <functional>

namespace video_menu {

struct Handlers {
  std::function<void(std::function<void()>)> run_on_ui_thread;
  std::function<void(bool)> set_fps_overlay;
};

void Configure(const std::filesystem::path& config_path, Handlers handlers);

}  // namespace video_menu
