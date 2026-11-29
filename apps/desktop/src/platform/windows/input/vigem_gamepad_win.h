/*
 * Windows ViGEmBus user-mode virtual Xbox 360 gamepad controller.
 * Talks directly to Nefarius ViGEmBus.sys over Win32 SetupAPI + DeviceIoControl
 * with zero external SDK dependencies and graceful degradation if absent.
 */

#ifndef _VIGEM_GAMEPAD_WIN_H_
#define _VIGEM_GAMEPAD_WIN_H_

#ifdef _WIN32

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <remote_action.h>

namespace crossdesk {

class ViGEmGamepadWin {
 public:
  using RumbleCallback = std::function<void(
      const std::string& remote_id, uint8_t index, uint8_t large_motor,
      uint8_t small_motor)>;

  explicit ViGEmGamepadWin(RumbleCallback on_rumble = {});
  ~ViGEmGamepadWin();

  ViGEmGamepadWin(const ViGEmGamepadWin&) = delete;
  ViGEmGamepadWin& operator=(const ViGEmGamepadWin&) = delete;

  bool ApplyState(const std::string& remote_id,
                  const RemoteAction::GamepadState& state);
  void ReleaseController(const std::string& remote_id);
  void Shutdown();

 private:
  struct VirtualPad;

  bool EnsureBusConnectedLocked();
  void CloseBusLocked();
  bool PlugInPadLocked(const std::string& remote_id, uint8_t index,
                       std::unique_ptr<VirtualPad>& out_pad);
  void UnplugPad(std::unique_ptr<VirtualPad> pad);
  bool SubmitReport(void* bus_handle, uint32_t serial_no,
                    const RemoteAction::GamepadState& state);
  void StartRumbleLoop(VirtualPad* pad);

  RumbleCallback on_rumble_;
  std::mutex mutex_;
  void* bus_handle_ = nullptr;
  bool driver_missing_logged_ = false;
  bool shutting_down_ = false;
  std::map<std::pair<std::string, uint8_t>, std::unique_ptr<VirtualPad>> pads_;
};

}  // namespace crossdesk

#endif  // _WIN32
#endif  // _VIGEM_GAMEPAD_WIN_H_

