#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>

namespace crossdesk {
// One desktop capture loop per host. These counters intentionally do not
// include the login desktop. Stop reporting a stale window after a switch.
struct CapturePerformance {
  std::atomic<bool> gpu{false}, idle{false};
  struct Report { int target=0, fresh=0, cached=0, conversion_us=-1, gpu_frames=0; };
  static CapturePerformance& Get() {
    static CapturePerformance value;
    return value;
  }
  using Clock = std::chrono::steady_clock;
  void Record(int target, bool cached, bool gpu_frame, int64_t conversion_us) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = Clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now-start_).count();
    if (ms > 2500 || target != target_) {
      report_ = {};
      Clear(now, target);
    } else if (ms >= 1000) {
      report_ = {target, Rate(new_, ms), Rate(repeats_, ms),
                 new_ ? int(us_/new_) : -1, Rate(gpu_count_,ms)};
      Clear(now, target);
    }
    if (cached) ++repeats_;
    else { ++new_; us_ += conversion_us; }
    if (gpu_frame) ++gpu_count_;
  }
  Report Snapshot() {
    std::lock_guard<std::mutex> lock(mutex_);
    return Clock::now()-start_ > std::chrono::seconds(2) ? Report{} : report_;
  }
 private:
  static int Rate(int n, int64_t ms) { return int((1000LL*n + ms/2)/ms); }
  void Clear(Clock::time_point now, int target) {
    start_ = now; target_ = target; new_ = repeats_ = gpu_count_ = 0; us_ = 0;
  }
  std::mutex mutex_;
  Clock::time_point start_{};
  Report report_{};
  int target_=0, new_=0, repeats_=0, gpu_count_=0;
  int64_t us_=0;
};
}
