#ifndef _SINGLE_DISPLAY_WIN_H_
#define _SINGLE_DISPLAY_WIN_H_

#include <Windows.h>
#include <sddl.h>

#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include "display_label.h"
#include "tablet_display_process.h"
#include "rd_log.h"

namespace crossdesk {

// Only the capture owner may request a tablet session. The independent helper
// holds the display lease until the original live layout has been restored.
class WindowsSingleDisplayGuard {
 public:
  static bool ExclusiveDesktopActive() {
    return GetSystemMetrics(SM_CMONITORS) == 1 && ActiveVirtualSource().has_value();
  }
  // Before selecting the initial capture output, recover only a marked,
  // abandoned session. The lease excludes helpers still restoring a layout.
  static void RecoverAtStartup() {
    Recovery rec{};
    if (!LoadRecovery(rec)) return;
    HANDLE lease = AcquireLease();
    if (!lease) return;
    if (ActiveVirtualSource(QDC_DATABASE_CURRENT)) {
      if (ActiveVirtualSource()) {
        if (!RecoverInterruptedLayout() && ActiveVirtualSource())
          RestoreBuiltInPanel(true);
      } else {
        Layout live;
        if (live.Read(QDC_ONLY_ACTIVE_PATHS) && !live.paths.empty() &&
            std::none_of(live.paths.begin(), live.paths.end(), IsMttVdd) &&
            live.Validate() && live.Set(SDC_APPLY | SDC_SAVE_TO_DATABASE) == ERROR_SUCCESS &&
            live.Matches(QDC_DATABASE_CURRENT)) ClearRecovery();
      }
    }
    ReleaseMutex(lease);
    CloseHandle(lease);
  }
  bool Tracked() const { return worker_.started(); }
  bool SessionFailed() const { return failed_session_; }
  static bool DriverPresent() {
    for (DWORD i = 0;; ++i) {
      DISPLAY_DEVICEW adapter{};
      adapter.cb = sizeof(adapter);
      if (!EnumDisplayDevicesW(nullptr, i, &adapter, 0)) return false;
      if (IsVirtualAdapter(adapter)) return true;
    }
  }
  const std::string& capture_display() const { return capture_display_; }
  void SetPreferredMode(UINT32 width, UINT32 height) {
    if (width >= 640 && height >= 480 && width <= 32768 && height <= 32768) {
      preferred_width_ = width;
      preferred_height_ = height;
    }
  }
  void ClearPreferredMode() {
    preferred_width_ = 0;
    preferred_height_ = 0;
  }
  void NoteModeTransition() {
    missing_output_polls_ = 0;
    next_probe_ = GetTickCount64() + 1200;
  }

  struct Scale {
    int percent = 0;
    bool accepted = false;
    std::vector<int> options;
  };

  // Keep a manual selection across the HDMI hotplug that reloads the
  // database. Never persist a physical output or an unowned virtual one.
  bool CommitSelectedMode(int width, int height) const {
    Recovery rec{};
    if (!LoadRecovery(rec) || !ActiveVirtualSource(QDC_DATABASE_CURRENT)) return true;
    Layout current;
    if (!current.Read(QDC_ONLY_ACTIVE_PATHS) || current.paths.size()!=1 ||
        !IsMttVdd(current.paths.front()) ||
        GetDisplayLabel(SourceName(current.paths.front())) != capture_display_) return false;
    const auto idx = current.paths.front().sourceInfo.modeInfoIdx;
    if (idx>=current.modes.size() || current.modes[idx].infoType!=DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE ||
        int(current.modes[idx].sourceMode.width)!=width ||
        int(current.modes[idx].sourceMode.height)!=height) return false;
    return current.Matches(QDC_DATABASE_CURRENT) ||
        (current.Validate() && current.Set(SDC_APPLY | SDC_SAVE_TO_DATABASE)==ERROR_SUCCESS &&
         current.Matches(QDC_DATABASE_CURRENT));
  }

  bool ActiveVirtualResolution(int* width, int* height) const {
    if (!width || !height || capture_display_.empty()) return false;
    const auto source = ActiveVirtualSource();
    if (!source) return false;
    const auto name = SourceName(*source);
    if (name.empty() || GetDisplayLabel(name) != capture_display_) return false;
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsW(name.c_str(), ENUM_CURRENT_SETTINGS, &mode) ||
        mode.dmPelsWidth == 0 || mode.dmPelsHeight == 0) {
      return false;
    }
    *width = static_cast<int>(mode.dmPelsWidth);
    *height = static_cast<int>(mode.dmPelsHeight);
    return true;
  }

  Scale DisplayScale(int requested) const {
    if (capture_display_.empty()) return {};
    const auto source = ActiveVirtualSource();
    if (!source || GetDisplayLabel(SourceName(*source)) != capture_display_) return {};
    const auto dpi = ReadScale(source->sourceInfo);
    if (!dpi) return {};
    Scale result;
    result.percent = kScales[dpi->current - dpi->minimum];
    result.options.assign(std::begin(kScales),
                          std::begin(kScales) + dpi->maximum - dpi->minimum + 1);
    if (requested == 0 || requested == result.percent) {
      result.accepted = true;
      return result;
    }
    const auto option = std::find(result.options.begin(), result.options.end(), requested);
    if (option == result.options.end()) return result;
    const auto& identity = source->sourceInfo;
    DpiSet set{{static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(UINT32(-4)), sizeof(DpiSet),
                identity.adapterId, identity.id},
               dpi->minimum + static_cast<int>(option - result.options.begin())};
    if (DisplayConfigSetDeviceInfo(&set.header) != ERROR_SUCCESS) return result;
    const auto active = ActiveVirtualSource();
    if (!active || active->sourceInfo.id != identity.id ||
        active->sourceInfo.adapterId.LowPart != identity.adapterId.LowPart ||
        active->sourceInfo.adapterId.HighPart != identity.adapterId.HighPart)
      return {};
    const auto actual = ReadScale(active->sourceInfo);
    if (!actual) return {};
    result.percent = kScales[actual->current - actual->minimum];
    result.options.assign(std::begin(kScales),
                          std::begin(kScales) + actual->maximum - actual->minimum + 1);
    result.accepted = result.percent == requested;
    return result;
  }

  // A lost exclusive desktop must not trigger another physical display
  // switch on every update tick. Only a new controller session can retry.
  void ResetSessionFailure() {
    failed_session_ = false;
    next_probe_ = 0;
  }

  bool Update() {
    const auto now = GetTickCount64();
    if (stopping_) {
      if (!Restore()) return false;
    }
    if (failed_session_) return false;
    if (!worker_.started()) {
      if (now < next_probe_) return false;
      next_probe_ = now + 2000;
      missing_output_polls_ = 0;
      if (!worker_.Start(preferred_width_, preferred_height_)) return false;
      deadline_ = now + 12000;
    }
    if (!worker_.running() || (!worker_.ready() && now >= deadline_))
      return Fail("display helper did not become ready");
    if (!worker_.ready()) return false;
    // Only reclaim a single virtual output that this host actually used.
    check_orphan_ = true;
    if (!capture_display_.empty() && now < next_probe_) return true;
    next_probe_ = now + 500;
    const auto active = ActiveVirtualDisplayName();
    if (active.empty() || (!capture_display_.empty() && active != capture_display_)) {
      if (!capture_display_.empty() && ++missing_output_polls_ < 4) {
        LOG_WARN("Tablet display: transient virtual output miss ({}/4); holding active display",
                 missing_output_polls_);
        return true;
      }
      return Fail("exclusive virtual output changed");
    }
    missing_output_polls_ = 0;
    if (capture_display_.empty())
      LOG_INFO("Tablet display: {} ready (exclusive)", active);
    capture_display_ = active;
    return true;
  }

  bool Restore(DWORD wait_ms = 0) {
    capture_display_.clear();
    missing_output_polls_ = 0;
    stopping_ = true;
    if (!worker_.Stop(wait_ms)) return false;
    stopping_ = false;
    return true;
  }

  // Called only in the display helper process. Its parent supplies inherited
  // handles, so a recycled PID cannot keep a disconnected desktop black.
  static int RunDisplayHelper(HANDLE parent, HANDLE stop, HANDLE ready,
                              UINT32 preferred_width = 0,
                              UINT32 preferred_height = 0) {
    HANDLE signals[] = {parent, stop};
    if (WaitForMultipleObjects(2, signals, FALSE, 0) != WAIT_TIMEOUT) return 1;
    HANDLE lease = AcquireLease();
    if (!lease) return 1;
    // Process exit releases the lease on every return path.
    Layout active;
    if (ActiveVirtualSource()) RecoverInterruptedLayout();
    if (!active.Read(QDC_ONLY_ACTIVE_PATHS)) return 1;
    // A previous helper may have been killed during shutdown. Older versions
    // also persisted the virtual-only layout. Do not refuse every login in
    // this state: the lease is ours and the output can be reused.
    const bool inherited = active.paths.size() == 1 && IsMttVdd(active.paths[0]);
    if (!inherited && !active.Validate()) return 1;
    if (inherited)
      LOG_WARN("Tablet display: taking over a pre-existing virtual-only desktop");
    const auto saved_physical_dpis = SnapshotPhysicalDpis(active.paths);
    if (WaitForMultipleObjects(2, signals, FALSE, 0) != WAIT_TIMEOUT) return 0;
    // The HDMI sink can disappear a few seconds after power-down. Windows
    // then reloads its saved topology. Persist only if we can restore it.
    Layout database;
    const bool pinned = !inherited && active.paths.size() > 1 &&
        database.Read(QDC_DATABASE_CURRENT) && database.Matches(QDC_ONLY_ACTIVE_PATHS) &&
        database.Validate() && SaveRecovery(database);
    bool applied = ApplyVirtualTopology(preferred_width, preferred_height, pinned);
    if (!applied && inherited && ActiveVirtualSource()) {
      LOG_WARN("Tablet display: mode change rejected, reusing verified exclusive output");
      applied = true;
    }
    if (!applied && !inherited && active.Matches(QDC_ONLY_ACTIVE_PATHS) &&
        (!pinned || database.Matches(QDC_DATABASE_CURRENT))) {
      if (pinned) ClearRecovery();
      return 1;
    }
    bool confirmed = false;
    for (unsigned i = 0; applied && i < 20; ++i) {
      if (WaitForMultipleObjects(2, signals, FALSE, 0) != WAIT_TIMEOUT) break;
      if (ActiveVirtualSource() && (!pinned || ActiveVirtualSource(QDC_DATABASE_CURRENT))) {
        confirmed = SetEvent(ready) != FALSE;
        break;
      }
      Sleep(100);
    }
    if (confirmed) WaitForMultipleObjects(2, signals, FALSE, INFINITE);
    // Only the helper that pinned the virtual layout restores the saved database.
    if (inherited) {
      Layout saved;
      if (saved.Read(QDC_DATABASE_CURRENT) &&
          KeepPhysicalPaths(saved.paths, saved.modes) && saved.Validate()) {
        active = std::move(saved);
      } else if (RestoreBuiltInPanel()) {
        LOG_WARN("Tablet display: recovered built-in panel from virtual-only desktop");
        return 0;
      } else {
        LOG_WARN("Tablet display: no safe physical layout, retaining original output");
      }
    }
    for (unsigned i = 0;; ++i) {
      // A user change or hotplug may already have replaced our pinned
      // output. Do not overwrite a different, valid physical layout.
      if (pinned && !database.Matches(QDC_DATABASE_CURRENT)) {
        Layout external;
        if (external.Read(QDC_DATABASE_CURRENT) && !external.paths.empty() &&
            std::none_of(external.paths.begin(), external.paths.end(), IsMttVdd) &&
            external.Matches(QDC_ONLY_ACTIVE_PATHS)) {
          ClearRecovery();
          return 0;
        }
      }
      const bool restored = !pinned || database.Matches(QDC_DATABASE_CURRENT) ||
          (ActiveVirtualSource(QDC_DATABASE_CURRENT) &&
           database.Set(SDC_APPLY | SDC_SAVE_TO_DATABASE) == ERROR_SUCCESS);
      if (restored && (active.Matches(QDC_ONLY_ACTIVE_PATHS) || active.Apply())) {
        Sleep(350);
        if (active.Matches(QDC_ONLY_ACTIVE_PATHS) &&
            (!pinned || database.Matches(QDC_DATABASE_CURRENT))) {
          if (pinned) ClearRecovery();
          RestorePhysicalDpis(saved_physical_dpis);
          LOG_INFO("Tablet display: live layout restored");
          return 0;
        }
      }
      // Recover visibility before the disconnect lock, but never switch away
      // from a physical desktop just because its refresh rate differs.
      if (i >= 5 && ActiveVirtualSource() && RestoreBuiltInPanel(pinned)) {
        RestorePhysicalDpis(saved_physical_dpis);
        LOG_WARN("Tablet display: restored internal panel after failed layout restore");
        return 0;
      }
      // Extend only after a physical target was unplugged. Forcing extend
      // during slow wakeups can change the primary monitor and its position.
      if (i >= 9 && MissingPhysicalTarget(active)) {
        SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY | SDC_TOPOLOGY_EXTEND);
        DetachLiveVirtual();
        Layout available;
        if (available.Read(QDC_ONLY_ACTIVE_PATHS) &&
            KeepPhysicalPaths(available.paths, available.modes) &&
            available.Apply() && available.Matches(QDC_ONLY_ACTIVE_PATHS)) {
          RestorePhysicalDpis(saved_physical_dpis);
          LOG_WARN("Tablet display: restored available physical outputs after monitor hotplug (preserved saved DB)");
          return 0;
        }
      }
      if (i == 2 || i % 60 == 59) LOG_WARN("Tablet display: retrying display layout restoration");
      Sleep(i < 5 ? 350 : 2000);
    }
  }

  void RemoveIdleVirtualDisplay() {
    if (Tracked()) return;
    if (!CleanupIdleDisplay(check_orphan_)) return;
    check_orphan_ = false;
  }

  // The idle poll runs after disconnect. The process handle may be gone
  // even when the helper died before restoring the layout.
  static bool CleanupIdleDisplay(bool owned) {
    Layout before;
    if (!before.Read(QDC_ONLY_ACTIVE_PATHS)) return false;
    if (std::none_of(before.paths.begin(), before.paths.end(), IsMttVdd))
      return true;
    Recovery rec{};
    if (!owned && before.paths.size() == 1 && !LoadRecovery(rec)) return true;
    HANDLE lease = AcquireLease();
    if (!lease) return false;
    bool done = false;
    // Never steal a display from a session holding the cross-process lease.
    if (ActiveVirtualSource() && RecoverInterruptedLayout()) {
      done = true;
    } else if ((owned || LoadRecovery(rec)) && ActiveVirtualSource()) {
      Layout saved;
      done = saved.Read(QDC_DATABASE_CURRENT) &&
             KeepPhysicalPaths(saved.paths, saved.modes) && saved.Validate() &&
             saved.Apply() && saved.Matches(QDC_ONLY_ACTIVE_PATHS);
      if (!done && ActiveVirtualSource()) done = RestoreBuiltInPanel(true);
    } else {
      done = DetachLiveVirtual();
    }
    ReleaseMutex(lease);
    CloseHandle(lease);
    return done;
  }

 private:
  // A direct LAN viewer and the service-owned RTC host live in separate
  // processes on the same interactive desktop. Only the capture owner switches it.
  static HANDLE AcquireLease() {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;0x100001;;;IU)(A;;0x100001;;;SY)(A;;0x100001;;;BA)",
            SDDL_REVISION_1, &sd, nullptr)) return nullptr;
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), sd, FALSE};
    HANDLE handle = CreateMutexExW(&sa, L"Local\\CrossDesk.TabletDisplay", 0,
                                   SYNCHRONIZE | MUTEX_MODIFY_STATE);
    LocalFree(sd);
    if (!handle) return nullptr;
    DWORD status = WaitForSingleObject(handle, 0);
    if (status == WAIT_OBJECT_0 || status == WAIT_ABANDONED) return handle;
    CloseHandle(handle);
    return nullptr;
  }

  static bool IsVirtualAdapter(const DISPLAY_DEVICEW& device) {
    return _wcsicmp(device.DeviceString, L"Virtual Display Driver") == 0 ||
           _wcsicmp(device.DeviceString, L"MttVDD Virtual Display Driver") == 0;
  }

  static constexpr UINT32 kWidth = 3000;
  static constexpr UINT32 kHeight = 2120;
  static constexpr UINT32 kHighWidth = 2400;
  static constexpr UINT32 kHighHeight = 1696;
  static constexpr UINT32 kBalancedWidth = 2016;
  static constexpr UINT32 kBalancedHeight = 1424;
  static constexpr UINT32 kCompactWidth = 1650;
  static constexpr UINT32 kCompactHeight = 1166;
  static constexpr int kScales[] = {100, 125, 150, 175, 200, 225,
                                    250, 300, 350, 400, 450, 500};
  // Windows uses private DisplayConfig packet types for per-source DPI.
  // Fail closed if the OS rejects these packets or returns an unknown range.
  struct DpiGet {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    LONG minimum, current, maximum;
  };
  struct DpiSet {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    LONG requested;
  };
  static_assert(sizeof(DpiGet) == 32 && sizeof(DpiSet) == 24);
  static std::optional<DpiGet> ReadScale(const DISPLAYCONFIG_PATH_SOURCE_INFO& source) {
    DpiGet dpi{{static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(UINT32(-3)), sizeof(DpiGet),
                source.adapterId, source.id}, 0, 0, 0};
    constexpr int count = static_cast<int>(std::size(kScales));
    if (DisplayConfigGetDeviceInfo(&dpi.header) != ERROR_SUCCESS ||
        dpi.minimum > 0 || dpi.minimum <= -count ||
        dpi.maximum < 0 || dpi.maximum >= count ||
        dpi.maximum - dpi.minimum >= count ||
        dpi.current < dpi.minimum || dpi.current > dpi.maximum) return std::nullopt;
    return dpi;
  }
  struct PhysicalDpiSnapshot {
    std::wstring source_name;
    LONG relative_scale = 0;
    int percent = 0;
  };
  static std::vector<PhysicalDpiSnapshot> SnapshotPhysicalDpis(
      const std::vector<DISPLAYCONFIG_PATH_INFO>& paths) {
    std::vector<PhysicalDpiSnapshot> result;
    for (const auto& path : paths) {
      if (IsMttVdd(path)) continue;
      const auto name = SourceName(path);
      if (name.empty()) continue;
      const auto dpi = ReadScale(path.sourceInfo);
      if (!dpi) continue;
      result.push_back(
          {name, dpi->current, kScales[dpi->current - dpi->minimum]});
    }
    return result;
  }
  static void RestorePhysicalDpis(
      const std::vector<PhysicalDpiSnapshot>& snapshots) {
    if (snapshots.empty()) return;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!ReadTopology(QDC_ONLY_ACTIVE_PATHS, &paths, &modes)) return;
    for (const auto& snap : snapshots) {
      for (const auto& path : paths) {
        if (IsMttVdd(path)) continue;
        if (_wcsicmp(SourceName(path).c_str(), snap.source_name.c_str()) != 0) {
          continue;
        }
        const auto cur = ReadScale(path.sourceInfo);
        if (!cur) break;
        const int cur_pct = kScales[cur->current - cur->minimum];
        if (cur_pct == snap.percent) break;
        // Find matching relative index for snap.percent in current valid range.
        const int count = cur->maximum - cur->minimum + 1;
        for (int idx = 0; idx < count; ++idx) {
          if (kScales[idx] == snap.percent) {
            DpiSet set{{static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(UINT32(-4)),
                        sizeof(DpiSet), path.sourceInfo.adapterId,
                        path.sourceInfo.id},
                       cur->minimum + idx};
            if (DisplayConfigSetDeviceInfo(&set.header) == ERROR_SUCCESS) {
              LOG_INFO("Tablet display: restored physical DPI {}% (was {}%)",
                       snap.percent, cur_pct);
            }
            break;
          }
        }
        break;
      }
    }
  }
  static constexpr UINT32 kConfig =
      SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES;

  static bool ReadTopology(UINT32 flags,
                           std::vector<DISPLAYCONFIG_PATH_INFO>* paths,
                           std::vector<DISPLAYCONFIG_MODE_INFO>* modes) {
    for (int attempt = 0; attempt < 3; ++attempt) {
      UINT32 count = 0, mode_count = 0;
      if (GetDisplayConfigBufferSizes(flags, &count, &mode_count) != ERROR_SUCCESS ||
          count == 0) return false;
      paths->resize(count);
      modes->resize(mode_count ? mode_count : 1);
      DISPLAYCONFIG_TOPOLOGY_ID topology{};
      const LONG status = QueryDisplayConfig(flags, &count, paths->data(),
                                             &mode_count, modes->data(),
                                             flags == QDC_DATABASE_CURRENT ? &topology : nullptr);
      if (status == ERROR_INSUFFICIENT_BUFFER) continue;
      if (status != ERROR_SUCCESS) return false;
      paths->resize(count);
      modes->resize(mode_count);
      return count > 0;
    }
    return false;
  }

  static std::wstring SourceName(const DISPLAYCONFIG_PATH_INFO& path) {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME name{};
    name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    name.header.size = sizeof(name);
    name.header.adapterId = path.sourceInfo.adapterId;
    name.header.id = path.sourceInfo.id;
    if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS) return {};
    return name.viewGdiDeviceName;
  }


  static bool IsMttVdd(const DISPLAYCONFIG_PATH_INFO& path) {
    const auto name = SourceName(path);
    if (name.empty()) return false;
    for (DWORD index = 0;; ++index) {
      DISPLAY_DEVICEW device{};
      device.cb = sizeof(device);
      if (!EnumDisplayDevicesW(nullptr, index, &device, 0)) return false;
      if (_wcsicmp(device.DeviceName, name.c_str()) != 0) continue;
      return IsVirtualAdapter(device);
    }
  }

  static bool KeepPhysicalPaths(std::vector<DISPLAYCONFIG_PATH_INFO>& paths,
                                std::vector<DISPLAYCONFIG_MODE_INFO>& modes) {
    const auto active_paths = paths.size();
    paths.erase(std::remove_if(paths.begin(), paths.end(), IsMttVdd), paths.end());
    if (paths.empty()) return false;
    if (paths.size() == active_paths) return true;
    std::vector<DISPLAYCONFIG_MODE_INFO> retained;
    std::vector<UINT32> indices(modes.size(), DISPLAYCONFIG_PATH_MODE_IDX_INVALID);
    auto retain = [&](UINT32& index) {
      if (index == DISPLAYCONFIG_PATH_MODE_IDX_INVALID) return true;
      if (index >= modes.size()) return false;
      if (indices[index] == DISPLAYCONFIG_PATH_MODE_IDX_INVALID) {
        indices[index] = static_cast<UINT32>(retained.size());
        retained.push_back(modes[index]);
      }
      index = indices[index];
      return true;
    };
    for (auto& path : paths)
      if (!retain(path.sourceInfo.modeInfoIdx) || !retain(path.targetInfo.modeInfoIdx))
        return false;
    modes.swap(retained);

    // Preserve monitor arrangement. Move the remaining group only if MttVDD
    // owned the origin, since Windows requires a desktop source at (0, 0).
    std::vector<UINT32> sources;
    for (const auto& path : paths) {
      const auto index = path.sourceInfo.modeInfoIdx;
      if (index >= modes.size() || modes[index].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
        return false;
      if (std::find(sources.begin(), sources.end(), index) == sources.end())
        sources.push_back(index);
    }
    for (const auto index : sources) {
      const auto& position = modes[index].sourceMode.position;
      if (position.x == 0 && position.y == 0) return true;
    }
    const auto origin = modes[sources.front()].sourceMode.position;
    for (const auto index : sources) {
      auto& position = modes[index].sourceMode.position;
      position.x -= origin.x;
      position.y -= origin.y;
    }
    return true;
  }

  static bool ApplyPhysicalTopology(std::vector<DISPLAYCONFIG_PATH_INFO>& paths,
                                    std::vector<DISPLAYCONFIG_MODE_INFO>& modes) {
    const auto path_count = static_cast<UINT32>(paths.size());
    const auto mode_count = static_cast<UINT32>(modes.size());
    auto status = SetDisplayConfig(path_count, paths.data(), mode_count,
                                   modes.data(), SDC_VALIDATE | kConfig);
    if (status == ERROR_SUCCESS)
      status = SetDisplayConfig(path_count, paths.data(), mode_count,
                                modes.data(), SDC_APPLY | kConfig);
    if (status != ERROR_SUCCESS) {
      LOG_WARN("Tablet display: restoring physical topology failed, status={}", status);
      return false;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> active;
    std::vector<DISPLAYCONFIG_MODE_INFO> active_modes;
    return ReadTopology(QDC_ONLY_ACTIVE_PATHS, &active, &active_modes) &&
           std::none_of(active.begin(), active.end(), IsMttVdd);
  }

  static std::optional<DISPLAYCONFIG_PATH_INFO> FindVirtualPath() {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!ReadTopology(QDC_ALL_PATHS, &paths, &modes)) return std::nullopt;
    for (const auto& path : paths)
      if ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) && IsMttVdd(path)) return path;
    for (const auto& path : paths) {
      if (path.targetInfo.targetAvailable && IsMttVdd(path)) return path;
    }
    return std::nullopt;
  }

  struct Layout {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;

    bool Read(UINT32 flags) { return ReadTopology(flags, &paths, &modes); }
    LONG Set(UINT32 flags) {
      return SetDisplayConfig(static_cast<UINT32>(paths.size()), paths.data(),
                              static_cast<UINT32>(modes.size()), modes.data(), kConfig | flags);
    }
    bool Validate() { return Set(SDC_VALIDATE) == ERROR_SUCCESS; }
    bool Apply() { return Set(SDC_APPLY) == ERROR_SUCCESS; }

    bool Matches(UINT32 query) const {
      Layout actual;
      if (!actual.Read(query) || actual.paths.size() != paths.size()) return false;
      for (const auto& path : paths) {
        auto found = std::find_if(actual.paths.begin(), actual.paths.end(), [&](const auto& p) {
          return SameTarget(p, path);
        });
        if (found == actual.paths.end() || found->targetInfo.rotation != path.targetInfo.rotation ||
            path.sourceInfo.modeInfoIdx >= modes.size() ||
            found->sourceInfo.modeInfoIdx >= actual.modes.size()) return false;
        const auto& rate = path.targetInfo.refreshRate;
        const auto& actual_rate = found->targetInfo.refreshRate;
        if (rate.Numerator && rate.Denominator && actual_rate.Numerator && actual_rate.Denominator &&
            uint64_t(rate.Numerator) * actual_rate.Denominator !=
                uint64_t(actual_rate.Numerator) * rate.Denominator) return false;
        if (modes[path.sourceInfo.modeInfoIdx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE ||
            actual.modes[found->sourceInfo.modeInfoIdx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
          return false;
        const auto& a = modes[path.sourceInfo.modeInfoIdx].sourceMode;
        const auto& b = actual.modes[found->sourceInfo.modeInfoIdx].sourceMode;
        if (a.width != b.width || a.height != b.height ||
            a.position.x != b.position.x || a.position.y != b.position.y) return false;
      }
      return true;
    }
  };

  // Store only identities and source geometry. Never replay pointers, old
  // adapter LUIDs or arbitrary driver data after an interrupted session.
  struct SavedPanel {
    UINT32 id, technology, width, height;
    LONG x, y;
    DISPLAYCONFIG_ROTATION rotation;
    DISPLAYCONFIG_RATIONAL rate;
  };
  struct Recovery {
    DWORD count = 0;
    SavedPanel panels[8]{};
  };
  static constexpr auto kRecoveryKey = L"Software\\CrossDesk\\DisplayRecovery";
  static bool SaveRecovery(const Layout& layout) {
    if (layout.paths.size() < 2 || layout.paths.size() > 8) return false;
    Recovery rec{};
    bool hdmi = false;
    for (const auto& p : layout.paths) {
      if (IsMttVdd(p) || p.sourceInfo.modeInfoIdx >= layout.modes.size()) return false;
      hdmi |= p.targetInfo.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI;
      const auto& mode = layout.modes[p.sourceInfo.modeInfoIdx].sourceMode;
      rec.panels[rec.count++] = {p.targetInfo.id, UINT32(p.targetInfo.outputTechnology),
          mode.width, mode.height, mode.position.x, mode.position.y,
          p.targetInfo.rotation, p.targetInfo.refreshRate};
    }
    if (!hdmi) return false;
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRecoveryKey, 0, nullptr, 0,
                        KEY_SET_VALUE | KEY_QUERY_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
      return false;
    const bool saved = RegSetValueExW(key, L"PhysicalV1", 0, REG_BINARY,
        reinterpret_cast<const BYTE*>(&rec), sizeof(rec)) == ERROR_SUCCESS &&
        RegFlushKey(key) == ERROR_SUCCESS;
    RegCloseKey(key);
    return saved;
  }
  static void ClearRecovery() {
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kRecoveryKey, L"PhysicalV1");
  }
  static bool LoadRecovery(Recovery& rec) {
    DWORD bytes = sizeof(rec);
    return RegGetValueW(HKEY_CURRENT_USER, kRecoveryKey, L"PhysicalV1",
             RRF_RT_REG_BINARY, nullptr, &rec, &bytes) == ERROR_SUCCESS &&
           bytes == sizeof(rec) && rec.count >= 2 && rec.count <= 8;
  }
  // Called only under the same cross-process lease used by the helper.
  static bool RecoverInterruptedLayout() {
    Recovery rec{};
    if (!LoadRecovery(rec) || !ActiveVirtualSource(QDC_DATABASE_CURRENT)) return false;
    Layout all, restored;
    if (!all.Read(QDC_ALL_PATHS)) return false;
    for (DWORD i = 0; i < rec.count; ++i) {
      const auto& panel = rec.panels[i];
      if (panel.width < 640 || panel.height < 480 ||
          panel.width > 32768 || panel.height > 32768) return false;
      for (auto p : all.paths) {
        if (p.targetInfo.id != panel.id || !p.targetInfo.targetAvailable ||
            UINT32(p.targetInfo.outputTechnology) != panel.technology || IsMttVdd(p)) continue;
        if (std::any_of(restored.paths.begin(), restored.paths.end(), [&](const auto& old) {
              return SameTarget(old, p) || (old.sourceInfo.id == p.sourceInfo.id &&
                   old.sourceInfo.adapterId.LowPart == p.sourceInfo.adapterId.LowPart &&
                   old.sourceInfo.adapterId.HighPart == p.sourceInfo.adapterId.HighPart);
            })) continue;
        DISPLAYCONFIG_MODE_INFO m{};
        m.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
        m.adapterId = p.sourceInfo.adapterId;
        m.id = p.sourceInfo.id;
        m.sourceMode.width = panel.width;
        m.sourceMode.height = panel.height;
        m.sourceMode.pixelFormat = DISPLAYCONFIG_PIXELFORMAT_32BPP;
        m.sourceMode.position = {panel.x, panel.y};
        p.flags = DISPLAYCONFIG_PATH_ACTIVE;
        p.targetInfo.rotation = panel.rotation;
        p.targetInfo.refreshRate = panel.rate;
        p.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
        p.sourceInfo.modeInfoIdx = static_cast<UINT32>(restored.modes.size());
        restored.paths.push_back(p);
        restored.modes.push_back(m);
        break;
      }
    }
    if (restored.paths.size() == rec.count && restored.Validate() &&
        restored.Set(SDC_APPLY | SDC_SAVE_TO_DATABASE) == ERROR_SUCCESS) {
      if (restored.Matches(QDC_DATABASE_CURRENT)) ClearRecovery();
      return true;
    }
    return false;
  }

  static bool SameTarget(const DISPLAYCONFIG_PATH_INFO& a, const DISPLAYCONFIG_PATH_INFO& b) {
    return a.targetInfo.id == b.targetInfo.id &&
           a.targetInfo.adapterId.HighPart == b.targetInfo.adapterId.HighPart &&
           a.targetInfo.adapterId.LowPart == b.targetInfo.adapterId.LowPart;
  }
  // A legacy virtual-only database has no usable monitor coordinates. Only
  // choose a positively identified laptop panel, never an arbitrary external
  // output. Persist a fallback only when correcting our own pinned database.
  static bool RestoreBuiltInPanel(bool recover_database = false) {
    Layout all;
    if (!all.Read(QDC_ALL_PATHS)) return false;
    for (auto path : all.paths) {
      const auto tech = path.targetInfo.outputTechnology;
      if (!path.targetInfo.targetAvailable ||
          (tech != DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL &&
           tech != DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED &&
           tech != DISPLAYCONFIG_OUTPUT_TECHNOLOGY_LVDS) ||
          IsMttVdd(path)) continue;
      path.flags = DISPLAYCONFIG_PATH_ACTIVE;
      path.sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
      path.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
      Layout panel{{path}, {}};
      Layout now;
      if (panel.Validate() && panel.Apply() && now.Read(QDC_ONLY_ACTIVE_PATHS) &&
          now.paths.size() == 1 && SameTarget(now.paths.front(), path)) {
        Recovery rec{};
        if (recover_database && LoadRecovery(rec) && ActiveVirtualSource(QDC_DATABASE_CURRENT) &&
            now.Validate() && now.Set(SDC_APPLY | SDC_SAVE_TO_DATABASE) == ERROR_SUCCESS &&
            now.Matches(QDC_DATABASE_CURRENT))
          ClearRecovery();
        return true;
      }
    }
    return false;
  }
  static bool MissingPhysicalTarget(const Layout& before) {
    Layout all;
    if (!all.Read(QDC_ALL_PATHS)) return false;
    return std::any_of(before.paths.begin(), before.paths.end(), [&](const auto& path) {
      return !IsMttVdd(path) && std::none_of(all.paths.begin(), all.paths.end(), [&](const auto& p) {
        return p.targetInfo.targetAvailable && SameTarget(p, path);
      });
    });
  }

  static bool ApplyVirtualTopology(UINT32 preferred_width = 0,
                                   UINT32 preferred_height = 0, bool pin = false) {
    auto target = FindVirtualPath();
    if (!target) return false;
    target->flags |= DISPLAYCONFIG_PATH_ACTIVE;
    target->sourceInfo.modeInfoIdx = 0;
    target->targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
    DISPLAYCONFIG_MODE_INFO mode{};
    mode.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
    mode.id = target->sourceInfo.id;
    mode.adapterId = target->sourceInfo.adapterId;
    // Prefer the controller's remembered/active resolution when supplied so
    // MttVDD boots directly into it without a 1650->target double switch or
    // fallback reset on restart; otherwise honor tablet-display.ini or 1650x1166.
    if (preferred_width >= 640 && preferred_height >= 480 &&
        preferred_width <= 32768 && preferred_height <= 32768) {
      mode.sourceMode.width = preferred_width;
      mode.sourceMode.height = preferred_height;
    } else {
      wchar_t module[32768]{};
      DWORD length = GetModuleFileNameW(nullptr, module, 32768);
      auto config = std::filesystem::path(module).parent_path() / L"tablet-display.ini";
      const UINT32 configured_width =
          length ? GetPrivateProfileIntW(L"tablet", L"width", kCompactWidth, config.c_str())
                 : kCompactWidth;
      if (configured_width == kWidth) {
        mode.sourceMode.width = kWidth;
        mode.sourceMode.height = kHeight;
      } else if (configured_width == kHighWidth) {
        mode.sourceMode.width = kHighWidth;
        mode.sourceMode.height = kHighHeight;
      } else if (configured_width == kBalancedWidth) {
        mode.sourceMode.width = kBalancedWidth;
        mode.sourceMode.height = kBalancedHeight;
      } else {
        mode.sourceMode.width = kCompactWidth;
        mode.sourceMode.height = kCompactHeight;
      }
    }
    mode.sourceMode.pixelFormat = DISPLAYCONFIG_PIXELFORMAT_32BPP;
    Layout exclusive{{*target}, {mode}};
    auto status = exclusive.Set(SDC_VALIDATE);
    if (status != ERROR_SUCCESS && mode.sourceMode.width == kWidth) {
      LOG_WARN("Tablet display: {}x{} validation failed (status={}), falling back to {}x{}",
               mode.sourceMode.width, mode.sourceMode.height, status,
               kHighWidth, kHighHeight);
      mode.sourceMode.width = kHighWidth;
      mode.sourceMode.height = kHighHeight;
      exclusive = Layout{{*target}, {mode}};
      status = exclusive.Set(SDC_VALIDATE);
    }
    if (status != ERROR_SUCCESS &&
        (mode.sourceMode.width != kCompactWidth ||
         mode.sourceMode.height != kCompactHeight)) {
      LOG_WARN("Tablet display: {}x{} validation failed (status={}), falling back to {}x{}",
               mode.sourceMode.width, mode.sourceMode.height, status,
               kCompactWidth, kCompactHeight);
      mode.sourceMode.width = kCompactWidth;
      mode.sourceMode.height = kCompactHeight;
      exclusive = Layout{{*target}, {mode}};
      status = exclusive.Set(SDC_VALIDATE);
    }
    if (status == ERROR_SUCCESS)
      status = exclusive.Set(SDC_APPLY | (pin ? SDC_SAVE_TO_DATABASE : 0));
    if (status != ERROR_SUCCESS) {
      LOG_WARN("Tablet display: SetDisplayConfig failed, status={}", status);
      return false;
    }
    PromoteVirtualRefreshRate(SourceName(*target), mode.sourceMode.width,
                              mode.sourceMode.height, 90);
    LOG_INFO("Tablet display: applied {}x{} exclusive mode",
             mode.sourceMode.width, mode.sourceMode.height);
    return true;
  }

  static void PromoteVirtualRefreshRate(const std::wstring& device,
                                        UINT32 width, UINT32 height,
                                        DWORD preferred_hz) {
    if (device.empty()) return;
    DEVMODEW current{};
    current.dmSize = sizeof(current);
    if (!EnumDisplaySettingsExW(device.c_str(), ENUM_CURRENT_SETTINGS, &current, 0))
      return;
    DEVMODEW best{};
    DWORD best_hz = current.dmDisplayFrequency;
    bool exact = (current.dmDisplayFrequency == preferred_hz);
    for (DWORD i = 0;; ++i) {
      DEVMODEW dm{};
      dm.dmSize = sizeof(dm);
      if (!EnumDisplaySettingsExW(device.c_str(), i, &dm, 0)) break;
      if (dm.dmPelsWidth != width || dm.dmPelsHeight != height ||
          dm.dmBitsPerPel != 32)
        continue;
      if (dm.dmDisplayFrequency == preferred_hz) {
        best = dm;
        best_hz = dm.dmDisplayFrequency;
        exact = true;
        break;
      }
      if (!exact && dm.dmDisplayFrequency > best_hz &&
          dm.dmDisplayFrequency <= 120) {
        best = dm;
        best_hz = dm.dmDisplayFrequency;
      }
    }
    if (best_hz <= current.dmDisplayFrequency || best.dmSize == 0) return;
    best.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY;
    const LONG rc = ChangeDisplaySettingsExW(device.c_str(), &best, nullptr, 0, nullptr);
    if (rc == DISP_CHANGE_SUCCESSFUL) {
      LOG_INFO("Tablet display: promoted {}x{} refresh rate {} -> {} Hz",
               width, height, current.dmDisplayFrequency, best_hz);
    } else {
      LOG_WARN("Tablet display: failed to promote refresh rate to {} Hz (rc={})",
               best_hz, rc);
    }
  }

  static std::optional<DISPLAYCONFIG_PATH_INFO> ActiveVirtualSource(UINT32 query = QDC_ONLY_ACTIVE_PATHS) {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!ReadTopology(query, &paths, &modes) || paths.size() != 1) return {};
    const auto target = std::find_if(paths.begin(), paths.end(), IsMttVdd);
    if (target == paths.end() || std::any_of(std::next(target), paths.end(), IsMttVdd))
      return {};
    const auto index = target->sourceInfo.modeInfoIdx;
    if (index >= modes.size() || modes[index].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
      return {};
    const auto& mode = modes[index].sourceMode;
    if (mode.width < 640 || mode.height < 480 ||
        mode.position.x != 0 || mode.position.y != 0)
      return {};
    return *target;
  }

  std::string ActiveVirtualDisplayName() const {
    const auto source = ActiveVirtualSource();
    return source ? GetDisplayLabel(SourceName(*source)) : std::string{};
  }

  bool Fail(const char* message) {
    failed_session_ = true;
    LOG_WARN("Tablet display: {}; pausing until disconnect", message);
    capture_display_.clear();
    missing_output_polls_ = 0;
    next_probe_ = GetTickCount64() + 2000;
    Restore();
    return false;
  }

  static bool DetachLiveVirtual() {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!ReadTopology(QDC_ONLY_ACTIVE_PATHS, &paths, &modes)) return false;
    const auto count = paths.size();
    if (!KeepPhysicalPaths(paths, modes)) return false;
    return count == paths.size() || ApplyPhysicalTopology(paths, modes);
  }

  TabletDisplayProcess worker_;
  bool failed_session_ = false;
  bool check_orphan_ = false;
  bool stopping_ = false;
  ULONGLONG next_probe_ = 0;
  ULONGLONG deadline_ = 0;
  unsigned missing_output_polls_ = 0;
  UINT32 preferred_width_ = 0;
  UINT32 preferred_height_ = 0;
  std::string capture_display_;
};

}  // namespace crossdesk

#endif
