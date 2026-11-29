#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "vigem_gamepad_win.h"

#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>

#include <chrono>
#include <cstring>
#include <vector>

#include "rd_log.h"

namespace crossdesk {
namespace {

// {96E42B22-F5E9-42F8-B043-ED0F932F014F}
constexpr GUID kVigemBusInterfaceGuid = {
    0x96E42B22,
    0xF5E9,
    0x42F8,
    {0xB0, 0x43, 0xED, 0x0F, 0x93, 0x2F, 0x01, 0x4F}};

constexpr ULONG kVigemCommonVersion = 0x0001;
constexpr DWORD kIoctlVigemBase = 0x801;

constexpr DWORD kIoctlVigemPluginTarget =
    CTL_CODE(FILE_DEVICE_BUS_EXTENDER, kIoctlVigemBase + 0x000, METHOD_BUFFERED,
             FILE_WRITE_DATA);
constexpr DWORD kIoctlVigemUnplugTarget =
    CTL_CODE(FILE_DEVICE_BUS_EXTENDER, kIoctlVigemBase + 0x001, METHOD_BUFFERED,
             FILE_WRITE_DATA);
constexpr DWORD kIoctlVigemCheckVersion =
    CTL_CODE(FILE_DEVICE_BUS_EXTENDER, kIoctlVigemBase + 0x002, METHOD_BUFFERED,
             FILE_WRITE_DATA);
constexpr DWORD kIoctlVigemWaitDeviceReady =
    CTL_CODE(FILE_DEVICE_BUS_EXTENDER, kIoctlVigemBase + 0x003, METHOD_BUFFERED,
             FILE_WRITE_DATA);
constexpr DWORD kIoctlXusbRequestNotification =
    CTL_CODE(FILE_DEVICE_BUS_EXTENDER, kIoctlVigemBase + 0x200, METHOD_BUFFERED,
             FILE_READ_DATA | FILE_WRITE_DATA);
constexpr DWORD kIoctlXusbSubmitReport =
    CTL_CODE(FILE_DEVICE_BUS_EXTENDER, kIoctlVigemBase + 0x201, METHOD_BUFFERED,
             FILE_WRITE_DATA);

enum VigemTargetType : ULONG {
  kXbox360Wired = 0,
};

struct VigemCheckVersion {
  ULONG Size;
  ULONG Version;
};

struct VigemPluginTarget {
  ULONG Size;
  ULONG SerialNo;
  VigemTargetType TargetType;
  USHORT VendorId;
  USHORT ProductId;
};

struct VigemUnplugTarget {
  ULONG Size;
  ULONG SerialNo;
};

struct VigemWaitDeviceReady {
  ULONG Size;
  ULONG SerialNo;
};

struct XusbReport {
  USHORT wButtons;
  BYTE bLeftTrigger;
  BYTE bRightTrigger;
  SHORT sThumbLX;
  SHORT sThumbLY;
  SHORT sThumbRX;
  SHORT sThumbRY;
};

struct XusbSubmitReport {
  ULONG Size;
  ULONG SerialNo;
  XusbReport Report;
};

struct XusbRequestNotification {
  ULONG Size;
  ULONG SerialNo;
  UCHAR LargeMotor;
  UCHAR SmallMotor;
  UCHAR LedNumber;
};

bool SyncDeviceIoControl(HANDLE handle, DWORD ioctl, void* in_buf,
                         DWORD in_size, void* out_buf, DWORD out_size,
                         DWORD* last_error = nullptr) {
  OVERLAPPED ov{};
  ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!ov.hEvent) {
    if (last_error) *last_error = GetLastError();
    return false;
  }
  DWORD transferred = 0;
  BOOL ok = DeviceIoControl(handle, ioctl, in_buf, in_size, out_buf, out_size,
                            &transferred, &ov);
  DWORD err = ok ? ERROR_SUCCESS : GetLastError();
  if (!ok && err == ERROR_IO_PENDING) {
    ok = GetOverlappedResult(handle, &ov, &transferred, TRUE);
    err = ok ? ERROR_SUCCESS : GetLastError();
  }
  CloseHandle(ov.hEvent);
  if (last_error) *last_error = err;
  return ok != FALSE;
}

HANDLE OpenVigemBusHandle() {
  GUID guid = kVigemBusInterfaceGuid;
  HDEVINFO dev_info = SetupDiGetClassDevsW(
      &guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
  if (dev_info == INVALID_HANDLE_VALUE) return nullptr;

  HANDLE result = nullptr;
  SP_DEVICE_INTERFACE_DATA iface_data{};
  iface_data.cbSize = sizeof(iface_data);
  for (DWORD idx = 0;
       SetupDiEnumDeviceInterfaces(dev_info, nullptr, &guid, idx, &iface_data);
       ++idx) {
    DWORD required_size = 0;
    SetupDiGetDeviceInterfaceDetailW(dev_info, &iface_data, nullptr, 0,
                                     &required_size, nullptr);
    if (required_size == 0) continue;
    std::vector<uint8_t> detail_buf(required_size);
    auto* detail =
        reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detail_buf.data());
    detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
    if (!SetupDiGetDeviceInterfaceDetailW(dev_info, &iface_data, detail,
                                          required_size, nullptr, nullptr)) {
      continue;
    }

    HANDLE h = CreateFileW(
        detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING |
            FILE_FLAG_WRITE_THROUGH | FILE_FLAG_OVERLAPPED,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) continue;

    VigemCheckVersion ver{};
    ver.Size = sizeof(ver);
    ver.Version = kVigemCommonVersion;
    if (SyncDeviceIoControl(h, kIoctlVigemCheckVersion, &ver, sizeof(ver),
                            nullptr, 0)) {
      result = h;
      break;
    }
    CloseHandle(h);
  }
  SetupDiDestroyDeviceInfoList(dev_info);
  return result;
}

}  // namespace

struct ViGEmGamepadWin::VirtualPad {
  std::string remote_id;
  uint8_t index = 0;
  ULONG serial_no = 0;
  HANDLE bus_handle = nullptr;  // Non-owning while alive; unplugged before bus closes.
  std::atomic<bool> stop{false};
  OVERLAPPED notify_ov{};
  HANDLE notify_event = nullptr;
  HANDLE stop_event = nullptr;
  std::thread notify_thread;
};

ViGEmGamepadWin::ViGEmGamepadWin(RumbleCallback on_rumble)
    : on_rumble_(std::move(on_rumble)) {}

ViGEmGamepadWin::~ViGEmGamepadWin() { Shutdown(); }

bool ViGEmGamepadWin::EnsureBusConnectedLocked() {
  if (bus_handle_) return true;
  bus_handle_ = OpenVigemBusHandle();
  if (!bus_handle_) {
    if (!driver_missing_logged_) {
      driver_missing_logged_ = true;
      LOG_WARN(
          "ViGEmBus virtual gamepad driver not available; remote gamepad input "
          "disabled");
    }
    return false;
  }
  driver_missing_logged_ = false;
  LOG_INFO("ViGEmBus virtual gamepad bus opened");
  return true;
}

void ViGEmGamepadWin::CloseBusLocked() {
  if (bus_handle_) {
    CloseHandle(static_cast<HANDLE>(bus_handle_));
    bus_handle_ = nullptr;
  }
}

bool ViGEmGamepadWin::PlugInPadLocked(const std::string& remote_id,
                                      uint8_t index,
                                      std::unique_ptr<VirtualPad>& out_pad) {
  if (!EnsureBusConnectedLocked()) return false;
  HANDLE bus = static_cast<HANDLE>(bus_handle_);

  ULONG chosen_serial = 0;
  for (ULONG serial = 1; serial <= 16; ++serial) {
    VigemPluginTarget req{};
    req.Size = sizeof(req);
    req.SerialNo = serial;
    req.TargetType = kXbox360Wired;
    DWORD err = ERROR_SUCCESS;
    if (SyncDeviceIoControl(bus, kIoctlVigemPluginTarget, &req, sizeof(req),
                            nullptr, 0, &err)) {
      chosen_serial = serial;
      break;
    }
    if (err != ERROR_ACCESS_DENIED && err != ERROR_INVALID_PARAMETER &&
        err != ERROR_OBJECT_ALREADY_EXISTS) {
      LOG_WARN("ViGEmBus plugin serial={} failed, err={}", serial, err);
    }
  }
  if (chosen_serial == 0) {
    LOG_WARN("ViGEmBus failed to allocate virtual Xbox 360 slot");
    return false;
  }

  VigemWaitDeviceReady ready{};
  ready.Size = sizeof(ready);
  ready.SerialNo = chosen_serial;
  DWORD ready_err = ERROR_SUCCESS;
  if (!SyncDeviceIoControl(bus, kIoctlVigemWaitDeviceReady, &ready,
                           sizeof(ready), nullptr, 0, &ready_err) &&
      ready_err != ERROR_INVALID_FUNCTION &&
      ready_err != ERROR_NOT_SUPPORTED) {
    LOG_WARN("ViGEmBus wait-ready serial={} returned err={}", chosen_serial,
             ready_err);
  }

  auto pad = std::make_unique<VirtualPad>();
  pad->remote_id = remote_id;
  pad->index = index;
  pad->serial_no = chosen_serial;
  pad->bus_handle = bus;
  pad->notify_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  pad->stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  StartRumbleLoop(pad.get());
  LOG_INFO("ViGEmBus virtual Xbox 360 controller plugged in: peer={} slot={} serial={}",
           remote_id, static_cast<int>(index), chosen_serial);
  out_pad = std::move(pad);
  return true;
}

void ViGEmGamepadWin::StartRumbleLoop(VirtualPad* pad) {
  if (!pad || !pad->notify_event || !pad->stop_event || !on_rumble_) return;
  pad->notify_thread = std::thread([this, pad]() {
    uint8_t last_large = 0;
    uint8_t last_small = 0;
    auto last_sent = std::chrono::steady_clock::time_point{};
    while (!pad->stop.load(std::memory_order_acquire)) {
      ResetEvent(pad->notify_event);
      std::memset(&pad->notify_ov, 0, sizeof(pad->notify_ov));
      pad->notify_ov.hEvent = pad->notify_event;

      XusbRequestNotification notify{};
      notify.Size = sizeof(notify);
      notify.SerialNo = pad->serial_no;
      DWORD transferred = 0;
      BOOL ok = DeviceIoControl(
          pad->bus_handle, kIoctlXusbRequestNotification, &notify,
          sizeof(notify), &notify, sizeof(notify), &transferred,
          &pad->notify_ov);
      DWORD err = ok ? ERROR_SUCCESS : GetLastError();
      if (!ok && err == ERROR_IO_PENDING) {
        HANDLE waits[2] = {pad->notify_event, pad->stop_event};
        const DWORD wait_res = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        if (wait_res != WAIT_OBJECT_0 ||
            pad->stop.load(std::memory_order_acquire)) {
          CancelIoEx(pad->bus_handle, &pad->notify_ov);
          GetOverlappedResult(pad->bus_handle, &pad->notify_ov, &transferred,
                              TRUE);
          break;
        }
        ok = GetOverlappedResult(pad->bus_handle, &pad->notify_ov, &transferred,
                                 FALSE);
        err = ok ? ERROR_SUCCESS : GetLastError();
      }
      if (pad->stop.load(std::memory_order_acquire)) break;
      if (!ok) {
        if (err == ERROR_OPERATION_ABORTED || err == ERROR_DEV_NOT_EXIST ||
            err == ERROR_DEVICE_NOT_CONNECTED ||
            err == ERROR_INVALID_HANDLE) {
          break;
        }
        Sleep(20);
        continue;
      }

      const uint8_t large = notify.LargeMotor;
      const uint8_t small = notify.SmallMotor;
      const auto now = std::chrono::steady_clock::now();
      const bool stopping_rumble = (large == 0 && small == 0);
      const bool changed = (large != last_large || small != last_small);
      if (changed || (!stopping_rumble &&
                      now - last_sent >= std::chrono::milliseconds(250))) {
        last_large = large;
        last_small = small;
        last_sent = now;
        try {
          on_rumble_(pad->remote_id, pad->index, large, small);
        } catch (...) {
        }
      }
    }
  });
}

void ViGEmGamepadWin::UnplugPad(std::unique_ptr<VirtualPad> pad) {
  if (!pad) return;
  pad->stop.store(true, std::memory_order_release);
  if (pad->stop_event) {
    SetEvent(pad->stop_event);
  }
  if (pad->bus_handle && pad->notify_event) {
    CancelIoEx(pad->bus_handle, &pad->notify_ov);
  }
  if (pad->notify_thread.joinable()) {
    pad->notify_thread.join();
  }
  if (pad->notify_event) {
    CloseHandle(pad->notify_event);
    pad->notify_event = nullptr;
  }
  if (pad->stop_event) {
    CloseHandle(pad->stop_event);
    pad->stop_event = nullptr;
  }
  if (pad->bus_handle && pad->serial_no != 0) {
    VigemUnplugTarget req{};
    req.Size = sizeof(req);
    req.SerialNo = pad->serial_no;
    SyncDeviceIoControl(pad->bus_handle, kIoctlVigemUnplugTarget, &req,
                        sizeof(req), nullptr, 0);
    LOG_INFO("ViGEmBus virtual Xbox 360 controller unplugged: peer={} slot={} serial={}",
             pad->remote_id, static_cast<int>(pad->index), pad->serial_no);
  }
}

bool ViGEmGamepadWin::SubmitReport(void* bus_handle, uint32_t serial_no,
                                   const RemoteAction::GamepadState& state) {
  XusbSubmitReport req{};
  req.Size = sizeof(req);
  req.SerialNo = serial_no;
  req.Report.wButtons = state.buttons;
  req.Report.bLeftTrigger = state.left_trigger;
  req.Report.bRightTrigger = state.right_trigger;
  req.Report.sThumbLX = state.thumb_lx;
  req.Report.sThumbLY = state.thumb_ly;
  req.Report.sThumbRX = state.thumb_rx;
  req.Report.sThumbRY = state.thumb_ry;
  return SyncDeviceIoControl(static_cast<HANDLE>(bus_handle),
                             kIoctlXusbSubmitReport, &req, sizeof(req), nullptr,
                             0);
}

bool ViGEmGamepadWin::ApplyState(const std::string& remote_id,
                                 const RemoteAction::GamepadState& state) {
  if (state.index >= 4) return false;
  const auto key = std::make_pair(remote_id, state.index);

  if (!state.connected) {
    std::unique_ptr<VirtualPad> removed;
    {
      std::lock_guard lock(mutex_);
      auto it = pads_.find(key);
      if (it == pads_.end()) return true;
      removed = std::move(it->second);
      pads_.erase(it);
    }
    UnplugPad(std::move(removed));
    std::lock_guard lock(mutex_);
    if (pads_.empty()) CloseBusLocked();
    return true;
  }

  HANDLE bus = nullptr;
  ULONG serial = 0;
  {
    std::lock_guard lock(mutex_);
    if (shutting_down_) return false;
    auto it = pads_.find(key);
    if (it == pads_.end()) {
      std::unique_ptr<VirtualPad> created;
      if (!PlugInPadLocked(remote_id, state.index, created)) return false;
      auto [inserted, _] = pads_.emplace(key, std::move(created));
      it = inserted;
    }
    bus = it->second->bus_handle;
    serial = it->second->serial_no;
  }

  return SubmitReport(bus, serial, state);
}

void ViGEmGamepadWin::ReleaseController(const std::string& remote_id) {
  std::vector<std::unique_ptr<VirtualPad>> removed;
  {
    std::lock_guard lock(mutex_);
    for (auto it = pads_.begin(); it != pads_.end();) {
      if (it->first.first == remote_id) {
        removed.push_back(std::move(it->second));
        it = pads_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& pad : removed) {
    UnplugPad(std::move(pad));
  }
  std::lock_guard lock(mutex_);
  if (pads_.empty()) CloseBusLocked();
}

void ViGEmGamepadWin::Shutdown() {
  std::vector<std::unique_ptr<VirtualPad>> removed;
  {
    std::lock_guard lock(mutex_);
    shutting_down_ = true;
    for (auto& [_, pad] : pads_) {
      removed.push_back(std::move(pad));
    }
    pads_.clear();
  }
  for (auto& pad : removed) {
    UnplugPad(std::move(pad));
  }
  std::lock_guard lock(mutex_);
  CloseBusLocked();
}

}  // namespace crossdesk

#endif  // _WIN32

