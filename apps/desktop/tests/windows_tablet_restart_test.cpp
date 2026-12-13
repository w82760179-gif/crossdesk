// Standalone Windows regression test. Run the real helper state machine with
// a simulated CCD database. No calls to the machine's display configuration.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <Windows.h>
#include <sddl.h>
#include <cassert>
#include <cstdio>
#include <vector>
#include <algorithm>
#include <string>
#include "tablet_display_process.h"
#include "display_label.h"
#include "rd_log.h"

namespace sim {
using Ids = std::vector<unsigned>;
Ids live, saved, connected;
bool ready, reboot, reject, persisted, promoted;
bool busy;
int polls, elapsed, restore_failures;
struct Restart {};

Ids& list(UINT32 q) {
  return q == QDC_DATABASE_CURRENT ? saved :
         q == QDC_ALL_PATHS ? connected : live;
}
LONG sizes(UINT32 q, UINT32* n, UINT32* m) {
  *n = *m = static_cast<UINT32>(list(q).size());
  return ERROR_SUCCESS;
}
LONG query(UINT32 q, UINT32* n, DISPLAYCONFIG_PATH_INFO* paths,
           UINT32* m, DISPLAYCONFIG_MODE_INFO* modes, DISPLAYCONFIG_TOPOLOGY_ID*) {
  sizes(q,n,m);
  for (unsigned i=0; i<*n; ++i) {
    const auto id=list(q)[i];
    auto& p=paths[i];
    p={};
    p.sourceInfo.id=p.targetInfo.id=id;
    p.sourceInfo.modeInfoIdx=i;
    p.targetInfo.modeInfoIdx=DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
    p.targetInfo.targetAvailable=TRUE;
    p.flags=DISPLAYCONFIG_PATH_ACTIVE;
    p.targetInfo.outputTechnology=id==1 ? DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL :
        id==2 ? DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI : DISPLAYCONFIG_OUTPUT_TECHNOLOGY_OTHER;
    auto& mode=modes[i];
    mode={};
    mode.id=id;
    mode.infoType=DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
    mode.sourceMode.width=id==15 ? 2016 : 1920;
    mode.sourceMode.height=id==15 ? 1424 : 1080;
    mode.sourceMode.position.x=i*1920;
  }
  return ERROR_SUCCESS;
}
LONG apply(UINT32 n, DISPLAYCONFIG_PATH_INFO* paths, UINT32,
           DISPLAYCONFIG_MODE_INFO*, UINT32 flags) {
  Ids ids;
  for (unsigned i=0; i<n; ++i) ids.push_back(paths[i].targetInfo.id);
  if (flags & SDC_SAVE_TO_DATABASE) persisted=true;
  if ((flags & SDC_APPLY) && ids==Ids{2,1} && restore_failures>0) {
    --restore_failures;
    return ERROR_BAD_CONFIGURATION;
  }
  if (reject && ids==Ids{15}) return ERROR_BAD_CONFIGURATION;
  if (flags & SDC_APPLY) {
    live=ids;
    if (flags & SDC_SAVE_TO_DATABASE) saved=live;
  }
  return ERROR_SUCCESS;
}
LONG info(DISPLAYCONFIG_DEVICE_INFO_HEADER* h) {
  if (h->type!=DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME) return ERROR_NOT_SUPPORTED;
  auto* s=reinterpret_cast<DISPLAYCONFIG_SOURCE_DEVICE_NAME*>(h);
  swprintf(s->viewGdiDeviceName,32,L"DISPLAY%u",h->id);
  return ERROR_SUCCESS;
}
BOOL devices(LPCWSTR, DWORD i, DISPLAY_DEVICEW* d, DWORD) {
  if (i>=3) return FALSE;
  swprintf(d->DeviceName,32,L"DISPLAY%u",i==2 ? 15u : i+1);
  wcscpy(d->DeviceString,i==2 ? L"Virtual Display Driver" : L"GPU");
  return TRUE;
}
BOOL settings(LPCWSTR, DWORD i, DEVMODEW* mode, DWORD) {
  if (i!=ENUM_CURRENT_SETTINGS && i!=0) return FALSE;
  mode->dmPelsWidth=2016; mode->dmPelsHeight=1424; mode->dmBitsPerPel=32;
  mode->dmDisplayFrequency=i==0 ? 90 : 60;
  return TRUE;
}
LONG change(LPCWSTR, DEVMODEW*, HWND, DWORD flags, LPVOID) {
  if (flags & CDS_UPDATEREGISTRY) persisted=true;
  promoted=true;
  return DISP_CHANGE_SUCCESSFUL;
}
BOOL signal(HANDLE) {
  assert(live==Ids{15});
  ready=true;
  return TRUE;
}
DWORD wait(DWORD, const HANDLE*, BOOL, DWORD ms) {
  assert(++polls<50);
  if (ms!=INFINITE) return WAIT_TIMEOUT;
  if (reboot) throw Restart{};
  return WAIT_OBJECT_0+1;
}
void pause(DWORD ms) { elapsed+=ms; assert(++polls<50); }
}
namespace sim {
std::vector<BYTE> recovery;
LONG writeRecovery(HKEY,LPCWSTR,DWORD,DWORD,const BYTE* data,DWORD size) {
  recovery.assign(data,data+size); return ERROR_SUCCESS;
}
LONG readRecovery(HKEY,LPCWSTR,LPCWSTR,DWORD,LPDWORD,void* data,DWORD* size) {
  if (recovery.empty() || *size!=recovery.size()) return ERROR_FILE_NOT_FOUND;
  std::memcpy(data,recovery.data(),*size);
  return ERROR_SUCCESS;
}
}
#define RegCreateKeyExW(...) ERROR_SUCCESS
#define RegSetValueExW sim::writeRecovery
#define RegGetValueW sim::readRecovery
#define RegDeleteKeyValueW(...) (sim::recovery.clear(),ERROR_SUCCESS)
#define RegFlushKey(...) ERROR_SUCCESS
#define RegCloseKey(...) ERROR_SUCCESS
#define GetDisplayConfigBufferSizes sim::sizes
#define QueryDisplayConfig sim::query
#define SetDisplayConfig sim::apply
#define DisplayConfigGetDeviceInfo sim::info
#define DisplayConfigSetDeviceInfo(...) ERROR_NOT_SUPPORTED
#define EnumDisplayDevicesW sim::devices
#define EnumDisplaySettingsExW sim::settings
#define ChangeDisplaySettingsExW sim::change
#define WaitForMultipleObjects sim::wait
#define SetEvent sim::signal
#define Sleep sim::pause
#define CreateMutexExW(...) (sim::busy ? nullptr : reinterpret_cast<HANDLE>(1))
#define ReleaseMutex(...) TRUE
#define CloseHandle(...) TRUE
#define WaitForSingleObject(...) WAIT_OBJECT_0
namespace sim {
ULONGLONG tick = 10000;
unsigned starts = 0;
struct Worker {
  bool active = false;
  bool started() const { return active; }
  bool running() const { return active; }
  bool ready() const { return active; }
  bool Start(UINT32, UINT32) { ++starts; active=true; return true; }
  bool Stop(DWORD) { active=false; return true; }
};
}
#define TabletDisplayProcess sim::Worker
#define GetTickCount64() sim::tick
#include "single_display_win.h"
#undef GetTickCount64
#undef TabletDisplayProcess
#undef CreateMutexExW
#undef ReleaseMutex
#undef CloseHandle
#undef WaitForSingleObject
#undef WaitForMultipleObjects
#undef SetEvent
#undef Sleep

namespace sim {
void run(const char* name, Ids initial, Ids db, Ids expected,
         bool power_loss=false, bool fail=false, Ids targets={1,2,15}) {
  live=initial; saved=db; connected=targets; reboot=power_loss; reject=fail;
  ready=persisted=promoted=false; polls=elapsed=0;
  const bool reuse=fail && initial==Ids{15};
  try {
    int status=crossdesk::WindowsSingleDisplayGuard::RunDisplayHelper(
        nullptr,nullptr,nullptr,2016,1424);
    assert(!reboot && status==(fail && !reuse ? 1 : 0));
  } catch (Restart&) {
    assert(reboot);
    live=saved;
    if (!recovery.empty()) {
      assert(live==Ids{15});
      busy=true;
      crossdesk::WindowsSingleDisplayGuard::RecoverAtStartup();
      assert(live==Ids{15} && !recovery.empty());
      busy=false;
      crossdesk::WindowsSingleDisplayGuard::RecoverAtStartup();
    }
  }
  assert(ready==(!fail || reuse) && promoted==!fail);
  if (restore_failures==0 && expected==db) {
    assert(recovery.empty() && saved==db);
    assert(persisted==(initial.size()==2 && initial==db && !fail));
  }
  if (expected!=db && initial.size()==2 && initial==db)
    assert(saved==expected && recovery.empty());
  if (initial.size()==1 || initial!=db || fail)
    assert(!persisted && saved==db);
  assert(live==expected);
  std::printf("PASS %s\n",name);
}

void idle_recovery() {
  using Guard=crossdesk::WindowsSingleDisplayGuard;
  live={15}; saved={2,1}; connected={1,2,15}; persisted=false;
  Guard::CleanupIdleDisplay(false);
  assert(live==Ids{15});
  std::puts("PASS leave unowned virtual-only display alone");
  busy=true;
  assert(!Guard::CleanupIdleDisplay(true) && live==Ids{15});
  std::puts("PASS leave active session alone");
  busy=false;
  assert(Guard::CleanupIdleDisplay(true) && live==saved && !persisted);
  std::puts("PASS idle recovery after helper exit");
}
}
int main() {
  {
    crossdesk::WindowsSingleDisplayGuard guard;
    sim::live={15};
    assert(guard.Update());
    sim::live={2,1};
    for (int i=0; i<120; ++i) {
      sim::tick+=500;
      const bool ok=guard.Update();
      assert(ok==(i<3));
      assert(sim::starts==1);
    }
    guard.ResetSessionFailure();
    sim::live={15};
    assert(guard.Update() && sim::starts==2);
    std::puts("PASS no relaunch after HDMI loss until a new session");
  }
  sim::run("dual HDMI primary",{2,1},{2,1},{2,1});
  sim::run("secondary HDMI restart",{1,2},{1,2},{1,2},true);
  sim::run("transient user layout",{1},{2,1},{1});
  sim::run("restart during exclusive capture",{2,1},{2,1},{2,1},true);
  sim::run("abandoned virtual session",{15},{2,1},{2,1});
  sim::run("legacy virtual-only boot",{15},{15},{1});
  sim::run("headless with no panel",{15},{15},{15},false,false,{15});
  sim::run("mode validation rejected",{2,1},{2,1},{2,1},false,true);
  sim::idle_recovery();
  sim::run("reuse live mode after rejection",{15},{2,1},{2,1},false,true);
  sim::restore_failures=4;
  sim::run("slow wake preserves both monitors",{2,1},{2,1},{2,1});
  sim::restore_failures=100;
  sim::run("persistent dual restore failure",{2,1},{2,1},{1});
  assert(sim::elapsed<5000);
}
