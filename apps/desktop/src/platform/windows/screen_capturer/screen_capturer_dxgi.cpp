#include "screen_capturer_dxgi.h"
#include "dxgi_video_processor.h"
#include "capture_performance.h"

#include <mmsystem.h>
#include <display_stream_id.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <string>
#include <vector>

#include "captured_cursor_state.h"
#include "cursor_frame_compositor.h"
#include "display_label.h"
#include "dxgi_cursor_state.h"
#include "libyuv.h"
#include "rd_log.h"
#include "windows_thread_dpi.h"
#include "../virtual_display/usbmmidd_virtual_display.h"

namespace crossdesk {

namespace {
class ScopedTimerResolution {
 public:
  explicit ScopedTimerResolution(UINT period_ms)
      : period_ms_(period_ms),
        active_(timeBeginPeriod(period_ms) == TIMERR_NOERROR) {}
  ~ScopedTimerResolution() {
    if (active_) timeEndPeriod(period_ms_);
  }
  ScopedTimerResolution(const ScopedTimerResolution&) = delete;
  ScopedTimerResolution& operator=(const ScopedTimerResolution&) = delete;

 private:
  UINT period_ms_;
  bool active_;
};

std::wstring GetOutputDeviceId(const std::wstring& device_name) {
  DISPLAY_DEVICEW device{sizeof(device)};
  if (!EnumDisplayDevicesW(device_name.c_str(), 0, &device,
                           EDD_GET_DEVICE_INTERFACE_NAME)) {
    return {};
  }
  return device.DeviceID;
}
}  // namespace

ScreenCapturerDxgi::ScreenCapturerDxgi() {}
ScreenCapturerDxgi::~ScreenCapturerDxgi() {
  Destroy();
}

int ScreenCapturerDxgi::Init(const int fps, cb_desktop_data cb) {
  fps_.store(fps, std::memory_order_relaxed);
  callback_ = cb;
  if (!callback_) {
    LOG_ERROR("DXGI: callback is null");
    return -1;
  }

  display_slots_.Reset();
  display_info_list_.clear();
  topology_refresh_requested_.store(false);
  EnumerateDisplays();
  if (display_info_list_.empty()) {
    LOG_ERROR("DXGI: no displays found");
    return -3;
  }

  monitor_index_ = 0;
  return 0;
}

int ScreenCapturerDxgi::Destroy() {
  Stop();
  ReleaseDuplication();
  outputs_.clear();
  display_info_list_.clear();
  display_slots_.Reset();
  d3d_context_.Reset();
  d3d_device_.Reset();
  if (nv12_frame_) {
    delete[] nv12_frame_;
    nv12_frame_ = nullptr;
    nv12_width_ = 0;
    nv12_height_ = 0;
  }
  return 0;
}

int ScreenCapturerDxgi::Start(bool show_cursor) {
  if (running_) return 0;
  show_cursor_ = show_cursor;

  if (!CreateDuplicationForMonitor(monitor_index_)) {
    LOG_ERROR("DXGI: create duplication failed for monitor {}",
              monitor_index_.load());
    return -1;
  }

  paused_ = false;
  running_ = true;
  thread_ = std::thread([this]() { CaptureLoop(); });
  return 0;
}

int ScreenCapturerDxgi::Stop() {
  if (!running_) return 0;
  running_ = false;
  if (thread_.joinable()) thread_.join();
  ReleaseDuplication();
  return 0;
}

int ScreenCapturerDxgi::Pause(int monitor_index) {
  paused_ = true;
  return 0;
}

int ScreenCapturerDxgi::Resume(int monitor_index) {
  paused_ = false;
  return 0;
}

int ScreenCapturerDxgi::SwitchTo(int monitor_index) {
  std::lock_guard<std::mutex> lock(switch_mutex_);
  if (monitor_index < 0 || monitor_index >= (int)display_info_list_.size()) {
    LOG_ERROR("DXGI: invalid monitor index {}", monitor_index);
    return -1;
  }
  if (monitor_index == monitor_index_ && (!running_ || duplication_)) return 0;
  // Select before Start without allocating a second D3D device/duplication.
  if (!running_) {
    monitor_index_ = monitor_index;
    return 0;
  }
  paused_ = true;
  const int previous = monitor_index_.exchange(monitor_index);
  ReleaseDuplication();
  if (!CreateDuplicationForMonitor(monitor_index)) {
    LOG_ERROR("DXGI: create duplication failed for monitor {}", monitor_index);
    // Keep the backend on the output it was capturing so the wrapper's index
    // and ours do not diverge after a rejected switch.
    monitor_index_ = previous;
    if (!CreateDuplicationForMonitor(previous)) {
      LOG_WARN("DXGI: could not restore duplication for monitor {}", previous);
    }
    paused_ = false;
    return -2;
  }
  paused_ = false;
  LOG_INFO("DXGI: switched to monitor {}:{}", monitor_index_.load(),
           display_info_list_[monitor_index_].name);
  return 0;
}

int ScreenCapturerDxgi::ResetToInitialMonitor() {
  return SwitchTo(0);
}

bool ScreenCapturerDxgi::EnumerateDisplays() {
  ScopedWindowsPhysicalCoordinates physical_coordinates;
  // Factories cache adapter topology. Refresh the factory as well as outputs.
  Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
  const HRESULT factory_result =
      CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()));
  if (FAILED(factory_result)) {
    LOG_ERROR("DXGI: CreateDXGIFactory1 failed, hr={}", (int)factory_result);
    return false;
  }
  struct Output {
    DisplayInfo display;
    Microsoft::WRL::ComPtr<IDXGIOutput> output;
    std::string identity;
  };
  std::vector<Output> current;
  Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
  for (UINT a = 0;
       factory->EnumAdapters(a, adapter.ReleaseAndGetAddressOf()) !=
       DXGI_ERROR_NOT_FOUND; ++a) {
    if (!adapter) break;
    Microsoft::WRL::ComPtr<IDXGIOutput> output;
    for (UINT o = 0; adapter->EnumOutputs(o, output.ReleaseAndGetAddressOf()) !=
                       DXGI_ERROR_NOT_FOUND; ++o) {
      if (!output) break;
      DXGI_OUTPUT_DESC desc{};
      if (FAILED(output->GetDesc(&desc)) || !desc.AttachedToDesktop) continue;
      MONITORINFOEX mi{};
      mi.cbSize = sizeof(mi);
      if (!GetMonitorInfo(desc.Monitor, &mi)) continue;
      const auto device_id = GetOutputDeviceId(desc.DeviceName);
      current.push_back({
          DisplayInfo(desc.Monitor, GetDisplayLabel(desc.DeviceName),
                       (mi.dwFlags & MONITORINFOF_PRIMARY) != 0,
                       mi.rcMonitor.left, mi.rcMonitor.top,
                       mi.rcMonitor.right, mi.rcMonitor.bottom),
          output, WideToUtf8(device_id.empty() ? desc.DeviceName : device_id)});
    }
  }
  std::stable_partition(current.begin(), current.end(),
                         [](const auto& item) { return item.display.is_primary; });
  std::vector<std::string> identities;
  for (const auto& item : current) identities.push_back(item.identity);
  const auto slots = display_slots_.Update(identities);
  std::vector<DisplayInfo> displays;
  std::vector<Microsoft::WRL::ComPtr<IDXGIOutput>> outputs;
  bool changed = slots.size() != display_info_list_.size();
  for (size_t slot = 0; slot < slots.size(); ++slot) {
    if (slots[slot] < 0) {
      auto missing = display_info_list_[slot];
      missing.handle = nullptr;
      missing.left = missing.top = missing.right = missing.bottom = 0;
      missing.width = missing.height = 0;
      missing.is_primary = false;
      displays.push_back(std::move(missing));
      outputs.emplace_back();
    } else {
      const auto& item = current[slots[slot]];
      displays.push_back(item.display);
      outputs.push_back(item.output);
    }
    if (slot >= display_info_list_.size()) continue;
    const auto& before = display_info_list_[slot];
    const auto& after = displays.back();
    changed = changed || before.handle != after.handle ||
              before.left != after.left || before.top != after.top ||
              before.right != after.right || before.bottom != after.bottom ||
              before.is_primary != after.is_primary || before.name != after.name;
  }
  display_info_list_ = std::move(displays);
  outputs_ = std::move(outputs);
  if (monitor_index_ < 0 || monitor_index_ >= (int)outputs_.size() ||
      !outputs_[monitor_index_]) {
    for (size_t slot = 0; slot < outputs_.size(); ++slot) {
      if (outputs_[slot]) {
        LOG_INFO("DXGI: auto-switching from unavailable slot {} to available slot {} ({})",
                 monitor_index_.load(), slot, display_info_list_[slot].name);
        monitor_index_ = static_cast<int>(slot);
        break;
      }
    }
  }
  if (changed) {
    for (size_t slot = 0; slot < display_info_list_.size(); ++slot) {
      const auto& display = display_info_list_[slot];
      LOG_INFO("DXGI: session display slot={} name='{}' available={} "
               "bounds=({},{};{},{}), selected={}",
               slot, display.name, outputs_[slot] != nullptr,
               display.left, display.top, display.right, display.bottom,
               static_cast<int>(slot) == monitor_index_.load());
    }
  }
  return changed;
}

bool ScreenCapturerDxgi::CreateDuplicationForMonitor(int monitor_index) {
  SharedDxgiCursorState().Reset();
  if (monitor_index < 0 || monitor_index >= (int)outputs_.size() ||
      !outputs_[monitor_index]) return false;

  // Outputs may move between GPU adapters when the display topology changes.
  // Desktop Duplication requires the D3D device to be created from the same
  // adapter as the selected IDXGIOutput.
  Microsoft::WRL::ComPtr<IDXGIAdapter> output_adapter;
  HRESULT hr = outputs_[monitor_index]->GetParent(
      IID_PPV_ARGS(output_adapter.GetAddressOf()));
  if (FAILED(hr) || !output_adapter) {
    LOG_ERROR("DXGI: get adapter for output {} failed, hr={}", monitor_index,
              (int)hr);
    return false;
  }

  UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#ifdef _DEBUG
  flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
  D3D_FEATURE_LEVEL feature_levels[] = {
      D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
      D3D_FEATURE_LEVEL_10_0};
  D3D_FEATURE_LEVEL out_level{};
  Microsoft::WRL::ComPtr<ID3D11Device> output_device;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> output_context;
  hr = D3D11CreateDevice(
      output_adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
      feature_levels, ARRAYSIZE(feature_levels), D3D11_SDK_VERSION,
      output_device.GetAddressOf(), &out_level, output_context.GetAddressOf());
  if (FAILED(hr)) {
    LOG_ERROR("DXGI: create D3D device for output adapter {} failed, hr={}",
              monitor_index, (int)hr);
    return false;
  }
  d3d_context_ = std::move(output_context);
  d3d_device_ = std::move(output_device);

  Microsoft::WRL::ComPtr<IDXGIOutput1> output1;
  hr = outputs_[monitor_index]->QueryInterface(
      IID_PPV_ARGS(output1.GetAddressOf()));
  if (FAILED(hr)) {
    LOG_ERROR("DXGI: Query IDXGIOutput1 failed, hr={}", (int)hr);
    return false;
  }

  duplication_.Reset();
  hr = output1->DuplicateOutput(d3d_device_.Get(), duplication_.GetAddressOf());
  if (FAILED(hr)) {
    LOG_ERROR("DXGI: DuplicateOutput failed, hr={}", (int)hr);
    return false;
  }

  staging_.Reset();
  DXGI_OUTDUPL_DESC desc{};
  duplication_->GetDesc(&desc);
  rotation_ = desc.Rotation;
  DXGI_ADAPTER_DESC adapter_desc{};
  output_adapter->GetDesc(&adapter_desc);
  DXGI_OUTPUT_DESC output_desc{};
  software_cursor_output_ =
      SUCCEEDED(outputs_[monitor_index]->GetDesc(&output_desc)) &&
      (IsUsbmmiddDisplayDevice(output_desc.DeviceName) ||
       IsMttVddDisplayDevice(output_desc.DeviceName));
  SharedDxgiCursorState().BeginOutput(
      display_info_list_[monitor_index].handle, software_cursor_output_);
  last_logged_cursor_embedding_ = -1;
  LOG_INFO("DXGI: duplication ready, monitor={}, rotation={}, software_cursor={}, adapter='{}'",
           monitor_index, static_cast<int>(rotation_), software_cursor_output_,
           WideToUtf8(adapter_desc.Description));
  return true;
}

void ScreenCapturerDxgi::ReleaseDuplication() {
  // A stopped candidate may be destroyed after its replacement has started.
  // Only the live duplication owns the shared pointer-plane state.
  if (duplication_) SharedDxgiCursorState().Reset();
  ++duplication_generation_;
  staging_.Reset();
  ReleaseAcquiredFrame();
  duplication_.Reset();
}

HRESULT ScreenCapturerDxgi::ReleaseAcquiredFrame() {
  if (!frame_acquired_) return S_OK;
  frame_acquired_ = false;
  const HRESULT result = duplication_->ReleaseFrame();
  if (FAILED(result))
    LOG_WARN("DXGI: ReleaseFrame failed, hr=0x{:08X}",
             static_cast<uint32_t>(result));
  return result;
}

class Nv12SlicePool {
 public:
  Nv12SlicePool() {
    workers_.reserve(kWorkerCount);
    for (int i = 0; i < kWorkerCount; ++i) {
      workers_.emplace_back([this, slice = i + 1] { WorkerLoop(slice); });
    }
  }
  ~Nv12SlicePool() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stop_ = true;
    }
    cv_.notify_all();
    for (auto& w : workers_) {
      if (w.joinable()) w.join();
    }
  }

  int Convert(const uint8_t* src, int src_stride, uint8_t* dst_y,
              uint8_t* dst_uv, int width, int height) {
    if (static_cast<int64_t>(width) * height < 1600 * 900 || height < 256) {
      return libyuv::ARGBToNV12(src, src_stride, dst_y, width, dst_uv, width,
                                width, height);
    }
    int y_edges[kTotalSlices + 1];
    y_edges[0] = 0;
    for (int i = 1; i < kTotalSlices; ++i) {
      y_edges[i] = ((height * i) / kTotalSlices) & ~1;
    }
    y_edges[kTotalSlices] = height;

    {
      std::lock_guard<std::mutex> lock(mutex_);
      src_ = src;
      src_stride_ = src_stride;
      dst_y_ = dst_y;
      dst_uv_ = dst_uv;
      width_ = width;
      for (int i = 0; i <= kTotalSlices; ++i) y_edges_[i] = y_edges[i];
      failed_.store(false, std::memory_order_relaxed);
      remaining_.store(kWorkerCount, std::memory_order_release);
      ++generation_;
    }
    cv_.notify_all();

    RunSlice(0);

    std::unique_lock<std::mutex> done_lock(done_mutex_);
    done_cv_.wait(done_lock, [this] {
      return remaining_.load(std::memory_order_acquire) == 0;
    });
    return failed_.load(std::memory_order_relaxed) ? -1 : 0;
  }

 private:
  static constexpr int kTotalSlices = 4;
  static constexpr int kWorkerCount = kTotalSlices - 1;

  void RunSlice(int slice) {
    const int y0 = y_edges_[slice];
    const int h = y_edges_[slice + 1] - y0;
    if (h <= 0) return;
    const int rc = libyuv::ARGBToNV12(
        src_ + static_cast<size_t>(y0) * src_stride_, src_stride_,
        dst_y_ + static_cast<size_t>(y0) * width_, width_,
        dst_uv_ + static_cast<size_t>(y0 / 2) * width_, width_, width_, h);
    if (rc != 0) failed_.store(true, std::memory_order_relaxed);
  }

  void WorkerLoop(int slice) {
    uint64_t seen = 0;
    for (;;) {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this, seen] { return stop_ || generation_ != seen; });
      if (stop_) return;
      seen = generation_;
      lock.unlock();

      RunSlice(slice);

      if (remaining_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        std::lock_guard<std::mutex> done_lock(done_mutex_);
        done_cv_.notify_one();
      }
    }
  }

  std::vector<std::thread> workers_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::mutex done_mutex_;
  std::condition_variable done_cv_;
  bool stop_ = false;
  uint64_t generation_ = 0;
  std::atomic<int> remaining_{0};
  std::atomic<bool> failed_{false};
  const uint8_t* src_ = nullptr;
  int src_stride_ = 0;
  uint8_t* dst_y_ = nullptr;
  uint8_t* dst_uv_ = nullptr;
  int width_ = 0;
  int y_edges_[kTotalSlices + 1] = {};
};

bool ScreenCapturerDxgi::ConvertFrame(int frame_monitor, bool* cursor_embedded,
                                      bool* cursor_composited,
                                      CursorFrameCompositor& compositor,
                                      Nv12SlicePool& nv12_pool) {
  *cursor_embedded = false;
  if (cursor_composited) *cursor_composited = false;
  if (!staging_) return false;
  D3D11_TEXTURE2D_DESC src_desc{};
  staging_->GetDesc(&src_desc);
  D3D11_MAPPED_SUBRESOURCE mapped{};
  const HRESULT hr =
      d3d_context_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped);
  if (FAILED(hr)) {
    return false;
  }

  auto pixels = static_cast<const uint8_t*>(mapped.pData);
  int stride = static_cast<int>(mapped.RowPitch);
  int logical_width = static_cast<int>(src_desc.Width);
  int logical_height = static_cast<int>(src_desc.Height);
  libyuv::RotationMode rotation = libyuv::kRotate0;
  switch (rotation_) {
    case DXGI_MODE_ROTATION_ROTATE90:
      rotation = libyuv::kRotate90;
      break;
    case DXGI_MODE_ROTATION_ROTATE180:
      rotation = libyuv::kRotate180;
      break;
    case DXGI_MODE_ROTATION_ROTATE270:
      rotation = libyuv::kRotate270;
      break;
    default:
      break;
  }
  if (rotation != libyuv::kRotate0) {
    const bool swap_axes = rotation != libyuv::kRotate180;
    const int rotated_width = swap_axes ? logical_height : logical_width;
    rotated_frame_.resize(static_cast<size_t>(logical_width) * logical_height *
                          4);
    if (libyuv::ARGBRotate(pixels, stride, rotated_frame_.data(),
                           rotated_width * 4, logical_width, logical_height,
                           rotation) != 0) {
      d3d_context_->Unmap(staging_.Get(), 0);
      return false;
    }
    pixels = rotated_frame_.data();
    stride = rotated_width * 4;
    if (swap_axes) std::swap(logical_width, logical_height);
  }
  int even_width = logical_width & ~1;
  int even_height = logical_height & ~1;
  if (even_width <= 0 || even_height <= 0) {
    d3d_context_->Unmap(staging_.Get(), 0);
    return false;
  }

  if (frame_monitor >= 0 &&
      frame_monitor < static_cast<int>(display_info_list_.size())) {
    const auto& display = display_info_list_[frame_monitor];
    CURSORINFO cursor{};
    cursor.cbSize = sizeof(cursor);
    if (GetCursorInfo(&cursor)) {
      const bool visible = (cursor.flags & CURSOR_SHOWING) != 0;
      const bool should_draw = SharedDxgiCursorState().ShouldDrawCursor(
          visible, display.handle);
      // show_cursor controls our extra composition, not cursors the OS has
      // already put in the texture. Publish that distinction for native
      // controllers as well, so they do not draw a second cursor.
      *cursor_embedded = visible && !should_draw &&
          MonitorFromPoint(cursor.ptScreenPos, MONITOR_DEFAULTTONULL) ==
              display.handle;
      if (show_cursor_.load(std::memory_order_relaxed) && should_draw) {
        if (const auto* composited =
                compositor.Draw(pixels, stride, even_width, even_height, cursor,
                                display.left, display.top)) {
          pixels = composited;
          stride = even_width * 4;
          *cursor_embedded = true;
          if (cursor_composited) *cursor_composited = true;
        }
      }
    }
  }

  int nv12_size = even_width * even_height * 3 / 2;
  if (!nv12_frame_ || nv12_width_ != even_width ||
      nv12_height_ != even_height) {
    delete[] nv12_frame_;
    nv12_frame_ = new unsigned char[nv12_size];
    nv12_width_ = even_width;
    nv12_height_ = even_height;
  }

  const int converted = nv12_pool.Convert(
      pixels, stride, nv12_frame_, nv12_frame_ + even_width * even_height,
      even_width, even_height);

  d3d_context_->Unmap(staging_.Get(), 0);
  return converted == 0;
}

void ScreenCapturerDxgi::CaptureLoop() {
  ScopedTimerResolution timer_resolution(1);
  ScopedWindowsPhysicalCoordinates physical_coordinates;
  CursorFrameCompositor cursor_compositor;
  Nv12SlicePool nv12_pool;
  int active_fps = (std::max)(1, fps_.load(std::memory_order_relaxed));
  int timeout_ms = (std::max)(1, 1000 / active_fps);
  auto frame_interval =
      std::chrono::nanoseconds(std::chrono::seconds(1)) / active_fps;
  auto next_frame_deadline = std::chrono::steady_clock::now() + frame_interval;
  const auto advance_deadline = [&] {
    const auto done = std::chrono::steady_clock::now();
    next_frame_deadline += frame_interval;
    if (next_frame_deadline <= done) {
      next_frame_deadline = done + frame_interval;
    }
  };
  bool cached_frame_valid = false;
  bool cached_cursor_embedded = false;
  bool cached_cursor_composited = false;
  int cached_monitor = -1;
  dxgi_video::Converter gpu;
  dxgi_video::Owned texture;
  uint64_t gpu_generation = 0;
  auto& metrics = CapturePerformance::Get();
  auto last_change = std::chrono::steady_clock::now();
  auto last_repeat = last_change;
  uint64_t cached_generation = 0;
  auto next_topology_check = std::chrono::steady_clock::now();
  unsigned acquire_failures = 0;
  auto cursor_revision = SharedDxgiCursorState().CursorVisibilityRevision();
  while (running_) {
    const int desired_fps = (std::max)(1, fps_.load(std::memory_order_relaxed));
    if (desired_fps != active_fps) {
      active_fps = desired_fps;
      timeout_ms = (std::max)(1, 1000 / active_fps);
      frame_interval =
          std::chrono::nanoseconds(std::chrono::seconds(1)) / active_fps;
      next_frame_deadline = std::chrono::steady_clock::now() + frame_interval;
    }
    if (paused_) {
      cached_frame_valid = false;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      continue;
    }

    // Duplication/staging textures belong to one monitor. Do not release or
    // replace them in SwitchTo while AcquireNextFrame/Map is using them.
    std::unique_lock capture_lock(switch_mutex_);
    if (paused_ || !running_) continue;
    const auto now = std::chrono::steady_clock::now();
    const auto revision = SharedDxgiCursorState().CursorVisibilityRevision();
    // An IDD can bake the pointer into the last desktop texture. Retire that
    // cached texture when the user helper hides/restores the system cursor;
    // pointer-only updates must not keep replaying its old image.
    const bool refresh = topology_refresh_requested_.exchange(false) ||
                         revision != cursor_revision;
    cursor_revision = revision;
    if (refresh || now >= next_topology_check) {
      next_topology_check = now + std::chrono::milliseconds(500);
      const bool changed = EnumerateDisplays();
      if (changed || refresh || !duplication_) {
        cached_frame_valid = false;
        ReleaseDuplication();
        CreateDuplicationForMonitor(monitor_index_.load());
        capture_lock.unlock();
        if (callback_)
          callback_(nullptr, ScreenCapturer::kDisplayTopologyChanged,
                    0, 0, "", nullptr);
        continue;
      }
    }
    if (!duplication_) {
      cached_frame_valid = false;
      capture_lock.unlock();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      continue;
    }

    const int frame_monitor = monitor_index_.load();
    if (gpu_generation != duplication_generation_) {
      texture.reset();
      gpu = dxgi_video::Converter{};
      gpu_generation = duplication_generation_;
      last_change = now;
    }
    const auto deliver_cached = [&](bool pointer_event) {
      if (!cached_frame_valid || cached_generation != duplication_generation_ ||
          cached_monitor != monitor_index_.load() || !callback_ || (!texture && !nv12_frame_))
        return;
      // Recompose from the clean staging texture only while we actively
      // composite a software cursor on top of staging_, or once after
      // disabling it so we never replay a stale self-composited cursor.
      // Do not re-map/re-convert unchanged frames solely because the OS/IDD
      // already baked its own cursor into staging_ (cached_cursor_embedded).
      const bool wants_software_compose =
          show_cursor_.load(std::memory_order_relaxed) &&
          (cached_monitor < 0 ||
           cached_monitor >= static_cast<int>(display_info_list_.size()) ||
           SharedDxgiCursorState().ShouldDrawCursor(
               true, display_info_list_[cached_monitor].handle));
      const auto tick = std::chrono::steady_clock::now();
      if (pointer_event || wants_software_compose) last_change = tick;
      // Reduce only identical timeout repeats, never pointer updates, new
      // presents, or the first second after activity. Keep a 10 Hz heartbeat.
      if (metrics.idle.load() && tick-last_change > std::chrono::seconds(1) &&
          tick-last_repeat < std::chrono::milliseconds(100)) return;
      last_repeat = tick;
      if (texture && (wants_software_compose || !metrics.gpu.load())) {
        // A GPU frame never populates CPU staging. Convert the matching
        // retained desktop, never a stale texture from a previous frame.
        gpu.Restore(d3d_context_.Get(), staging_.Get());
        texture.reset();
        cached_cursor_composited = true;
      }
      if ((wants_software_compose || cached_cursor_composited) &&
          !ConvertFrame(cached_monitor, &cached_cursor_embedded,
                        &cached_cursor_composited, cursor_compositor,
                        nv12_pool)) {
        cached_frame_valid = false;
        cached_cursor_composited = false;
        return;
      }
      const auto stream_id = MakeDisplayStreamId(cached_monitor);
      capture_lock.unlock();
      CapturedCursorFrameScope cursor_scope(cached_cursor_embedded);
      metrics.Record(active_fps,true,!!texture,0);
      callback_(texture ? nullptr : nv12_frame_, nv12_width_ * nv12_height_ * 3 / 2, nv12_width_,
                nv12_height_, stream_id.c_str(), texture ? &texture->desc : nullptr);
    };
    DXGI_OUTDUPL_FRAME_INFO frame_info{};
    Microsoft::WRL::ComPtr<IDXGIResource> desktop_resource;
    const auto wait_now = std::chrono::steady_clock::now();
    int wait_ms = 0;
    if (next_frame_deadline > wait_now) {
      wait_ms = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              next_frame_deadline - wait_now)
              .count());
      if (wait_ms == 0) wait_ms = 1;
    }
    wait_ms = (std::min)(wait_ms, timeout_ms);
    HRESULT hr = duplication_->AcquireNextFrame(
        wait_ms, &frame_info, desktop_resource.GetAddressOf());
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
      // DXGI explicitly reports an unchanged desktop. Re-emit only a frame
      // successfully acquired for this monitor to keep delivering static frames.
      deliver_cached(false);
      advance_deadline();
      continue;
    }
    // Never replay a cached image after an acquisition/conversion failure or
    // a backend rebuild. Display recovery retains the session privacy state.
    if (FAILED(hr)) {
      cached_frame_valid = false;
      LOG_ERROR("DXGI: AcquireNextFrame failed, hr={}", (int)hr);
      ReleaseDuplication();
      // A single ACCESS_LOST (mode switch, fullscreen toggle, UAC return) is
      // rebuilt on the next iteration. Only repeated failures fall back to
      // the 500 ms topology cadence so a broken output does not spin while
      // recreating D3D devices.
      if (++acquire_failures == 1) {
        next_topology_check = std::chrono::steady_clock::now();
      }
      continue;
    }
    frame_acquired_ = true;
    acquire_failures = 0;

    if (frame_monitor >= 0 &&
        frame_monitor < static_cast<int>(display_info_list_.size())) {
      SharedDxgiCursorState().Update(
          frame_info.LastMouseUpdateTime.QuadPart,
          frame_info.PointerPosition.Visible != FALSE,
          display_info_list_[frame_monitor].handle);
    }

    // A successful acquire can contain only a cursor update. It is not a new
    // desktop image; in particular, do not seed a newly rebuilt capture with
    // its surface. Keep the last confirmed desktop until a present arrives.
    if (frame_info.LastPresentTime.QuadPart == 0) {
      if (FAILED(ReleaseAcquiredFrame())) {
        cached_frame_valid = false;
        ReleaseDuplication();
        next_topology_check = std::chrono::steady_clock::now();
      } else {
        deliver_cached(true);
        advance_deadline();
      }
      continue;
    }
    cached_frame_valid = false;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> acquired_tex;
    if (desktop_resource) {
      hr = desktop_resource->QueryInterface(
          IID_PPV_ARGS(acquired_tex.GetAddressOf()));
      if (FAILED(hr)) {
        ReleaseAcquiredFrame();
        continue;
      }
    } else {
      ReleaseAcquiredFrame();
      continue;
    }

    D3D11_TEXTURE2D_DESC src_desc{};
    acquired_tex->GetDesc(&src_desc);

    if (!staging_) {
      D3D11_TEXTURE2D_DESC staging_desc = src_desc;
      staging_desc.Usage = D3D11_USAGE_STAGING;
      staging_desc.BindFlags = 0;
      staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      staging_desc.MiscFlags = 0;
      hr = d3d_device_->CreateTexture2D(&staging_desc, nullptr,
                                        staging_.GetAddressOf());
      if (FAILED(hr)) {
        LOG_ERROR("DXGI: CreateTexture2D staging failed, hr={}", (int)hr);
        ReleaseAcquiredFrame();
        continue;
      }
    }

    last_change = std::chrono::steady_clock::now();
    bool cursor_embedded = false;
    bool cursor_composited = false;
    texture.reset();
    if (metrics.gpu.load() &&
        (rotation_ == DXGI_MODE_ROTATION_IDENTITY || rotation_ == DXGI_MODE_ROTATION_UNSPECIFIED) &&
        frame_monitor >= 0 && frame_monitor < static_cast<int>(display_info_list_.size())) {
      const auto& display = display_info_list_[frame_monitor];
      CURSORINFO cursor{};
      cursor.cbSize = sizeof(cursor);
      if (GetCursorInfo(&cursor)) {
        const bool visible = (cursor.flags & CURSOR_SHOWING) != 0;
        const bool draw = SharedDxgiCursorState().ShouldDrawCursor(visible, display.handle);
        if (!(show_cursor_.load() && draw)) {
          cursor_embedded = visible && !draw &&
              MonitorFromPoint(cursor.ptScreenPos, MONITOR_DEFAULTTONULL) == display.handle;
          texture = gpu.Convert(d3d_device_.Get(),d3d_context_.Get(),acquired_tex.Get(),src_desc);
        }
      }
    }
    bool converted = !!texture;
    if (converted) {
      if (nv12_frame_ && (nv12_width_ != static_cast<int>(src_desc.Width) ||
                          nv12_height_ != static_cast<int>(src_desc.Height))) {
        delete[] nv12_frame_;
        nv12_frame_ = nullptr;
      }
      nv12_width_ = src_desc.Width;
      nv12_height_ = src_desc.Height;
    } else {
      d3d_context_->CopyResource(staging_.Get(), acquired_tex.Get());
      converted = ConvertFrame(frame_monitor, &cursor_embedded, &cursor_composited,
                               cursor_compositor, nv12_pool);
    }
    const auto conversion_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now()-last_change).count();

    const std::string stream_id = MakeDisplayStreamId(frame_monitor);
    cached_generation = duplication_generation_;
    if (converted && frame_monitor == monitor_index_.load() && callback_) {
      if (last_logged_cursor_embedding_ < 0 ||
          (software_cursor_output_ &&
           last_logged_cursor_embedding_ != static_cast<int>(cursor_embedded))) {
        LOG_DEBUG("DXGI cursor: monitor={} usbmmidd={} mouse_update={} "
                 "separate_pointer_visible={} pointer_shape_bytes={} "
                 "compose_cursor={} embedded={}",
                 frame_monitor, software_cursor_output_,
                 frame_info.LastMouseUpdateTime.QuadPart,
                 frame_info.PointerPosition.Visible != FALSE,
                 frame_info.PointerShapeBufferSize,
                 show_cursor_.load(std::memory_order_relaxed), cursor_embedded);
        last_logged_cursor_embedding_ = static_cast<int>(cursor_embedded);
      }
    }
    // A mode/desktop transition can invalidate the acquire during readback.
    // Do not publish that frame if releasing it reports the lost capture.
    if (FAILED(ReleaseAcquiredFrame())) {
      ReleaseDuplication();
      next_topology_check = std::chrono::steady_clock::now();
      continue;
    }
    capture_lock.unlock();

    if (converted && frame_monitor == monitor_index_.load() && callback_) {
      CapturedCursorFrameScope cursor_scope(cursor_embedded);
      metrics.Record(active_fps,false,!!texture,conversion_us);
      callback_(texture ? nullptr : nv12_frame_, nv12_width_ * nv12_height_ * 3 / 2, nv12_width_,
                nv12_height_, stream_id.c_str(), texture ? &texture->desc : nullptr);
      cached_cursor_embedded = cursor_embedded;
      cached_cursor_composited = cursor_composited;
      cached_monitor = frame_monitor;
      cached_frame_valid = true;
      advance_deadline();
    }
  }
}

}  // namespace crossdesk
