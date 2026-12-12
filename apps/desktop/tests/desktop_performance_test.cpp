// Standalone test. Compile with libs/wire/src/remote_action.cpp and C++17.
#include "../src/gui/features/devices/capture_cadence.h"
#include "video_frame_cadence.h"
#include <remote_action.h>
#include <cassert>
#include <cstring>
using namespace crossdesk;
int main() {
  using namespace std::chrono;
  for (int fps : {30,60,90}) {
    for (int phase : {0,1}) {
      steady_clock::time_point next{};
      int rate=0;
      minirtc::VideoFrameCadence rtc;
      for (int i=0;i<10*fps;++i) {
        int64_t us=1000000 + 1000000LL*i/fps + (i%2==phase ? 2500 : 0);
        auto at=steady_clock::time_point(duration_cast<steady_clock::duration>(microseconds(us)));
        assert(AdmitDesktopFrame(at,fps,next,rate));
        assert(rtc.Accept(us,fps));
        assert(!AdmitDesktopFrame(at,fps,next,rate));
      }
    }
  }
  for(unsigned flags=0;flags<8;flags++){
    RemoteAction send{},out{};
    send.type=video_settings;
    send.vs={2,90,1,99,false,flags};
    assert(out.from_json(send.to_json()));
    assert(out.vs.capture_flags==flags && out.vs.request_id==99);
  }
  RemoteAction report{},received{};
  report.type=video_codec_status;
  std::strcpy(report.vcs.encoder,"AV1");
  report.video_performance={90,60,29,300,89,87,86,4500,5,0,1,0,1};
  assert(received.from_json(report.to_json()));
  assert(received.video_performance==report.video_performance);
  assert(!received.from_json(R"({"type":11,"video_settings":{"request_id":9,"quality":2,"frame_rate":90,"preference":0,"capture_flags":8}})"));
}
