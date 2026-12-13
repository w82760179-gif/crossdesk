package cn.crossdesk.mobile;
import org.json.*;
import org.junit.Test;
import static org.junit.Assert.*;
public class SessionPerformanceTest {
 @Test public void ignoreLegacyCaptureOptions()throws Exception{
    RemoteVideoSettings st=new RemoteVideoSettings(1);
    st.setSupported(true);
    for(int flags=0; flags<8; flags++){
      RemoteVideoSettings.Values v=new RemoteVideoSettings.Values(2,90,1);
      long request=st.begin(v);
      JSONObject ack=v.status(request,true);
      ack.getJSONObject("video_settings").put("capture_flags",flags);
      st.receive(ack);
      assertFalse(st.pending);
      assertEquals(90,st.applied.frameRate);
      assertFalse(st.applied.status(request,true).getJSONObject("video_settings").has("capture_flags"));
      request=st.begin(new RemoteVideoSettings.Values(2,60,1));st.expire(request);
      assertEquals(90,st.selection.frameRate);
    }
 }
 @Test public void measuredStats()throws Exception{
    RemoteNetworkStatistics s=new RemoteNetworkStatistics();
    s.receivePerformance(new JSONArray("[90,60,29,600,89,87,86,4000,5,0,1,0,1]"),5);
    s.receive(new RemoteNetworkStatistics.Report(new JSONObject("{\"decoded_fps\":82,\"received_fps\":85,\"decode_us\":3210}")),5);
    for(int i=0;i<80;i++)s.frame(i+1,48,1650,1166,5+i*.0125);
    RemoteNetworkStatistics.Snapshot r=s.snapshot(5.99);
    assertEquals(80,r.fps);assertEquals(12.5,r.p95Gap,.01);
    assertTrue(r.details(90).contains("85 / 82"));
    assertTrue(r.details(90).contains("87 / 86"));
    assertNull(s.snapshot(8).performance);
    assertNull(s.snapshot(8).report);
    s.receivePerformance(new JSONArray("[1]"),10);
    assertNull(s.snapshot(10).performance);
 }
 @Test public void touchOrder(){
    java.util.List<Runnable> q=new java.util.ArrayList<>();
    StringBuilder trace=new StringBuilder();
    OrderedPointerQueue queue=new OrderedPointerQueue(q::add,(x,y)->trace.append((int)x));
    queue.move(1,0);queue.move(2,0);queue.execute(()->trace.append('K'));queue.move(3,0);
    for(Runnable r:q)r.run();assertEquals("2K3",trace.toString());
 }
 @Test public void queuedTouchBoundaries(){
    java.util.List<Runnable> tasks=new java.util.ArrayList<>();
    StringBuilder trace=new StringBuilder();
    OrderedPointerQueue q=new OrderedPointerQueue(tasks::add,(x,y)->trace.append('M'),
        (ids,phases,xs,ys,n)->{
            assertEquals(2,n);assertEquals(1,phases[0]);assertEquals(7,ids[1]);
            assertEquals(xs[0],ys[1],0f);trace.append((int)xs[0]);
        });
    q.execute(()->trace.append('D'));
    for(int i=1;i<=6;i++){
        q.touchMove(new int[]{2,7},new int[]{1,1},new float[]{i,0},new float[]{0,i},2);
        if(i==3)q.execute(()->trace.append('U'));
    }
    q.execute(()->trace.append('C'));
    for(Runnable r:tasks)r.run();
    assertEquals("D3U6C",trace.toString());
 }
 @Test public void throttledPointerMovesAndClickBarrier(){
    java.util.List<Runnable> tasks=new java.util.ArrayList<>();
    java.util.List<Runnable> scheduled=new java.util.ArrayList<>();
    java.util.List<Long> delays=new java.util.ArrayList<>();
    long[] now={0L};
    StringBuilder trace=new StringBuilder();
    OrderedPointerQueue queue=new OrderedPointerQueue(
        tasks::add,
        (cmd,delay)->{scheduled.add(cmd);delays.add(delay);return null;},
        ()->now[0],
        (x,y)->trace.append((int)x).append(','),
        null,null,11_000_000L);
    // First move dispatches immediately with 0ms delay.
    queue.move(10,0);
    assertEquals(1,tasks.size());
    assertTrue(scheduled.isEmpty());
    tasks.remove(0).run();
    assertEquals("10,",trace.toString());
    // Subsequent moves within 11ms coalesce into one scheduled dispatch.
    now[0]=3_000_000L;queue.move(20,0);
    now[0]=6_000_000L;queue.move(30,0);
    now[0]=9_000_000L;queue.move(40,0);
    assertTrue(tasks.isEmpty());
    assertEquals(1,scheduled.size());
    assertEquals(8_000_000L,(long)delays.get(0));
    now[0]=11_000_000L;scheduled.remove(0).run();
    assertEquals("10,40,",trace.toString());
    // Barrier execute() flushes the latest delayed move strictly before click.
    now[0]=15_000_000L;queue.move(50,0);
    now[0]=16_000_000L;queue.move(60,0);
    assertEquals(1,scheduled.size());
    now[0]=17_000_000L;queue.execute(()->trace.append("CLICK,"));
    assertEquals(2,tasks.size());
    while(!tasks.isEmpty())tasks.remove(0).run();
    // Stale scheduled timer firing after flush must be a no-op.
    now[0]=22_000_000L;scheduled.remove(0).run();
    assertEquals("10,40,60,CLICK,",trace.toString());
    // After >=11ms idle, next move dispatches immediately again.
    now[0]=40_000_000L;queue.move(70,0);
    assertEquals(1,tasks.size());
    assertTrue(scheduled.isEmpty());
    tasks.remove(0).run();
    assertEquals("10,40,60,CLICK,70,",trace.toString());
 }
}
