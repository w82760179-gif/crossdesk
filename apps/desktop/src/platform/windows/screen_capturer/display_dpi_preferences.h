#ifndef _DISPLAY_DPI_PREFERENCES_H_
#define _DISPLAY_DPI_PREFERENCES_H_

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include "rd_log.h"

namespace crossdesk {

// Persists per-controller, per-resolution Windows DPI scale preferences and
// provides resolution-aware defaults when a controller connects at an unseen
// virtual display resolution.
class DisplayDpiPreferences {
 public:
  void Load(const std::filesystem::path& path) {
    if (loaded_ && path_ == path) return;
    path_ = path;
    loaded_ = true;
    auto_dpi_enabled_ = true;
    preferences_.clear();
    if (path_.empty() || !std::filesystem::exists(path_)) return;
    try {
      std::ifstream in(path_);
      if (!in.is_open()) return;
      nlohmann::json root;
      in >> root;
      if (!root.is_object()) return;
      if (root.contains("auto_dpi_enabled") && root["auto_dpi_enabled"].is_boolean()) {
        auto_dpi_enabled_ = root["auto_dpi_enabled"].get<bool>();
      }
      if (root.contains("preferences") && root["preferences"].is_object()) {
        for (const auto& [controller_id, modes] : root["preferences"].items()) {
          if (controller_id.empty() || !modes.is_object()) continue;
          auto& by_mode = preferences_[controller_id];
          for (const auto& [mode_key, val] : modes.items()) {
            if (!val.is_number_integer()) continue;
            const int pct = val.get<int>();
            if (ValidPercent(pct)) by_mode[mode_key] = pct;
          }
        }
      }
    } catch (const std::exception& e) {
      LOG_WARN("Display DPI preferences load failed: {}", e.what());
    }
  }

  bool auto_dpi_enabled() const { return auto_dpi_enabled_; }

  std::optional<int> Lookup(const std::string& controller_id, int width,
                            int height) const {
    if (controller_id.empty() || width <= 0 || height <= 0) return std::nullopt;
    const auto cit = preferences_.find(controller_id);
    if (cit == preferences_.end()) return std::nullopt;
    const auto mit = cit->second.find(ModeKey(width, height));
    if (mit == cit->second.end()) return std::nullopt;
    return mit->second;
  }

  bool Remember(const std::string& controller_id, int width, int height,
                int percent) {
    if (controller_id.empty() || width <= 0 || height <= 0 ||
        !ValidPercent(percent)) {
      return false;
    }
    const std::string key = ModeKey(width, height);
    auto& slot = preferences_[controller_id][key];
    if (slot == percent) return false;
    slot = percent;
    Save();
    return true;
  }

  static int RecommendDpi(int width, int height,
                          const std::vector<int>& options) {
    int ideal = 100;
    if (width >= 3000 || height >= 2000) {
      ideal = 225;
    } else if (width >= 2700) {
      ideal = 175;
    } else if (width >= 2400 && height >= 1350) {
      ideal = 150;
    } else if (width >= 1900 && height >= 1000) {
      ideal = 125;
    }
    if (options.empty()) return ideal;
    int best = options.front();
    int best_diff = std::abs(best - ideal);
    for (int opt : options) {
      const int diff = std::abs(opt - ideal);
      if (diff < best_diff) {
        best = opt;
        best_diff = diff;
      }
    }
    return best;
  }

  static std::string ModeKey(int width, int height) {
    return std::to_string(width) + "x" + std::to_string(height);
  }

 private:
  static bool ValidPercent(int percent) {
    return percent >= 100 && percent <= 500 && (percent % 25 == 0);
  }

  void Save() const {
    if (path_.empty()) return;
    try {
      if (path_.has_parent_path()) {
        std::filesystem::create_directories(path_.parent_path());
      }
      nlohmann::json root;
      root["version"] = 1;
      root["auto_dpi_enabled"] = auto_dpi_enabled_;
      nlohmann::json prefs = nlohmann::json::object();
      for (const auto& [controller_id, modes] : preferences_) {
        nlohmann::json m = nlohmann::json::object();
        for (const auto& [mode_key, pct] : modes) {
          m[mode_key] = pct;
        }
        prefs[controller_id] = std::move(m);
      }
      root["preferences"] = std::move(prefs);

      auto tmp = path_;
      tmp += ".tmp";
      {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out.is_open()) return;
        out << root.dump(2) << "\n";
      }
      std::error_code ec;
      std::filesystem::rename(tmp, path_, ec);
      if (ec) {
        std::filesystem::remove(path_, ec);
        std::filesystem::rename(tmp, path_, ec);
      }
    } catch (const std::exception& e) {
      LOG_WARN("Display DPI preferences save failed: {}", e.what());
    }
  }

  std::filesystem::path path_;
  bool loaded_ = false;
  bool auto_dpi_enabled_ = true;
  std::map<std::string, std::map<std::string, int>> preferences_;
};

}  // namespace crossdesk

#endif  // _DISPLAY_DPI_PREFERENCES_H_
