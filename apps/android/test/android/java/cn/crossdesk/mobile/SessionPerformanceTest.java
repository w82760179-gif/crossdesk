package cn.crossdesk.mobile;
import org.json.*;
import org.junit.Test;
import static org.junit.Assert.*;
public class SessionPerformanceTest {
 @Test public void switchesAndRollback()throws Exception{
    RemoteVideoSettings st=new RemoteVideoSettings(1);
    st.setSupported(true);
    for(int f=0;f<8;f++){
      RemoteVideoSettings.Values v=new RemoteVideoSettings.Values(2,90,1,f);
      long request=st.begin(v);st.receive(v.status(request,true));
      assertEquals(f,st.applied.flags);
      assertEquals(f^1,v.change(3,1-(f&1)).flags);
      assertEquals(f&3,v.change(2,1).flags);
      assertEquals(f,v.change(1,60).flags);
      request=st.begin(v.change(1,60));st.expire(request);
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
}