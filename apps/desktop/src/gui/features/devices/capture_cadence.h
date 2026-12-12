#pragma once
#include <chrono>
namespace crossdesk {
inline bool AdmitDesktopFrame(std::chrono::steady_clock::time_point now, int fps,
                              std::chrono::steady_clock::time_point& next_frame_deadline_,
                              int& cadence_rate_) {
  const auto interval =
      std::chrono::nanoseconds(std::chrono::seconds(1)) / (fps > 0 ? fps : 1);
  if (fps != cadence_rate_ || next_frame_deadline_ == std::chrono::steady_clock::time_point{}) {
    cadence_rate_ = fps;
    next_frame_deadline_ = now;
  }
  // Keep phase across short alternating capture jitter. Never bank multiple
  // credits when the source was idle, or when live settings changed.
  if (now + interval / 4 < next_frame_deadline_) {
    return false;
  }
  next_frame_deadline_ += interval;
  if (next_frame_deadline_ <= now) {
    next_frame_deadline_ = now + interval;
  }
  return true;
}
} // namespace crossdesk
