package cn.crossdesk.mobile;

import org.json.JSONObject;
import org.junit.Test;
import static org.junit.Assert.*;

public class NetworkStatisticsTest {
    static JSONObject report(int mode,boolean srtp,double rtt)throws Exception{
        return new JSONObject().put("mode",mode).put("srtp",srtp).put("rtt",rtt).put("video",traffic(8000000,0,.02)).put("audio",traffic(64000,0,.01)).put("data",traffic(2000,3000,.03)).put("total",traffic(8066000,3000,.06));
    }
    private static JSONObject traffic(long in,long out,double loss)throws Exception{return new JSONObject().put("inbound",in).put("outbound",out).put("loss",loss);}

    @Test public void staleReportsAndRttExpireIndependently()throws Exception{
        RemoteNetworkStatistics state=new RemoteNetworkStatistics();state.receive(new RemoteNetworkStatistics.Report(report(0,true,20)),10);state.receive(new RemoteNetworkStatistics.Report(report(0,true,100)),11);assertEquals(40,state.snapshot(11).rtt,.0001);
        for(double invalid:new double[]{-1,2001})state.receive(new RemoteNetworkStatistics.Report(report(0,true,invalid)),12);
        assertEquals(40,state.snapshot(13.99).rtt,.0001);assertTrue(Double.isNaN(state.snapshot(14).rtt));assertNotNull(state.snapshot(14).report);assertNull(state.snapshot(15).report);
        state.receive(new RemoteNetworkStatistics.Report(report(0,true,0)),16);assertEquals(0,state.snapshot(16).rtt,0);
    }
    @Test public void submittedFramesAreCountedOnceAndIdleVideoExpires(){
        RemoteNetworkStatistics state=new RemoteNetworkStatistics();state.frame(1,100,1920,1080,10);state.frame(1,100,1920,1080,10.1);state.frame(2,200,1920,1080,10.2);
        assertEquals(2,state.snapshot(10.3).fps);assertEquals(150,state.snapshot(10.3).latency,.0001);assertEquals("1920 × 1080",state.snapshot(10.3).resolution());assertEquals(1,state.snapshot(11).fps);assertEquals(0,state.snapshot(11.3).fps);assertTrue(Double.isNaN(state.snapshot(11.3).latency));
    }

    @Test public void videoBurstsSurviveCleanReportsAndExpire()throws Exception{
        RemoteNetworkStatistics state=new RemoteNetworkStatistics();
        JSONObject bad=report(1,true,85).put("received_fps",45).put("decoded_fps",42);
        bad.getJSONObject("video").put("loss",.025);
        state.receive(new RemoteNetworkStatistics.Report(bad),10.1);
        JSONObject clean=report(1,true,80);
        clean.getJSONObject("video").put("loss",0);
        state.receive(new RemoteNetworkStatistics.Report(clean),10.9);
        assertTrue(state.snapshot(11).recent.contains("2.5%  45/42/0"));
        assertTrue(state.snapshot(12).recent.contains("2.5%"));
        assertTrue(state.snapshot(26).recent.isEmpty());
        state.receive(new RemoteNetworkStatistics.Report(clean),27);
        assertTrue(state.snapshot(27).recent.isEmpty());
    }
    @Test public void crossWindowGapAndReset()throws Exception{
        RemoteNetworkStatistics state=new RemoteNetworkStatistics();
        state.frame(1,30,800,600,10.98);
        state.snapshot(11);
        state.frame(2,80,800,600,11.08);
        assertTrue(state.snapshot(12).recent.contains("100 ms"));
        state.receive(new RemoteNetworkStatistics.Report(report(1,true,90)),12.1);
        state.resetVideo();
        state.frame(3,55,1920,1080,12.2);
        RemoteNetworkStatistics.Snapshot after=state.snapshot(12.3);
        assertNotNull(after.report);
        assertTrue(after.recent.isEmpty());
    }
    @Test public void circularBufferKeepsNewestMeasurements(){
        RemoteNetworkStatistics state=new RemoteNetworkStatistics();
        for(int i=1;i<=500;i++)state.frame(i,i,800,600,1+i*.001);
        RemoteNetworkStatistics.Snapshot s=state.snapshot(1.5);
        assertEquals(240,s.fps);assertEquals(380.5,s.latency,.00001);
        assertEquals(1,s.p95Gap,.00001);
        assertEquals(0,state.snapshot(2.51).fps);
    }
}
