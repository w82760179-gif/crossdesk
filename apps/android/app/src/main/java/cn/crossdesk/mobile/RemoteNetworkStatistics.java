package cn.crossdesk.mobile;

import org.json.JSONObject;
import java.util.ArrayDeque;
import java.util.Locale;

/** Monotonic, thread-safe measurements; the UI samples these once a second, as on iOS. */
final class RemoteNetworkStatistics {
    static final class Traffic {
        final long inbound,outbound;final double loss;
        Traffic(JSONObject json){inbound=json.optLong("inbound",-1);outbound=json.optLong("outbound",-1);loss=json.optDouble("loss",Double.NaN);}
    }
    static final class Report {
        final Traffic[] traffic=new Traffic[4];final int mode;final boolean srtp;final double rtt;
        final String decoder;
        final int receivedFps,decodedFps,decodeUs;
        Report(JSONObject json){
            String[] keys={"video","audio","data","total"};
            for(int i=0;i<keys.length;i++){JSONObject item=json.optJSONObject(keys[i]);traffic[i]=item==null?null:new Traffic(item);}
            mode=json.optInt("mode",2);srtp=json.optBoolean("srtp");rtt=json.optDouble("rtt",Double.NaN);
            decoder=json.optString("decoder","");
            receivedFps=json.optInt("received_fps",-1);
            decodedFps=json.optInt("decoded_fps",-1);
            decodeUs=json.optInt("decode_us",-1);
        }
    }
    static final class Snapshot {
        final Report report;final int fps,width,height;final double latency,rtt;
        final String remoteEncoder,localDecoder;
        int[] performance;
        double p95Gap=Double.NaN,maxGap=Double.NaN;
        private static String us(int value){
            return value<0?"—":String.format(Locale.ROOT,"%.1f ms",value/1000.0);
        }
        String details(float screenHz) {
            StringBuilder s=new StringBuilder();
            if(performance!=null){
                int[] p=performance;
                s.append("目标   ").append(p[0]>0?p[0]+" FPS":"—")
                 .append("     新画面 / 缓存   ").append(p[1]).append(" / ").append(p[2])
                 .append("\n转色提交   ").append(us(p[3])).append("     GPU   ").append(p[4]).append(" FPS")
                 .append("\n送编 / 编出   ").append(p[5]).append(" / ").append(p[6]).append(" FPS")
                 .append("\n编码   ").append(us(p[7])).append("     预计排队   ").append(p[8]<0?"—":p[8]+" ms")
                 .append("\n每秒跳过 · 限帧 / 忙 / 排队 / 码控")
                 .append("\n").append(p[9]).append("  /  ").append(p[10]).append("  /  ").append(p[11]).append("  /  ").append(p[12]);
            }else s.append("等待电脑端性能数据（需 2.2.0）");
            if(report!=null && report.receivedFps>=0){
                s.append("\n收齐 / 解码   ").append(report.receivedFps).append(" / ").append(report.decodedFps)
                 .append(" FPS\n解码   ").append(us(report.decodeUs));
            }
            s.append("\n显示提交   ").append(fps).append(" FPS     屏幕   ").append(screenHz>0?Math.round(screenHz)+" Hz":"—")
             .append("\n提交间隔 P95 / 最长   ").append(latency(p95Gap)).append(" / ").append(latency(maxGap));
            return s.toString();
        }
        Snapshot(Report report,int fps,int width,int height,double latency,double rtt,String remoteEncoder,String localDecoder){this.report=report;this.fps=fps;this.width=width;this.height=height;this.latency=latency;this.rtt=rtt;this.remoteEncoder=remoteEncoder;this.localDecoder=localDecoder;}
        String mode(){return report==null?"—":report.mode==0?L10n.tr("P2P 直连"):report.mode==1?L10n.tr("TURN 中继"):"—";}
        String resolution(){return width>0&&height>0?width+" × "+height:"—";}
    }
    private static final class Frame {
        final double time,latency;Frame(double time,double latency){this.time=time;this.latency=latency;}
    }
    private Report report;
    private int[] performance;
    private double performanceTime;
    synchronized void receivePerformance(org.json.JSONArray array,double now){
        performance=null;
        if(array==null || array.length()!=13)return;
        int[] sample=new int[13];
        for(int i=0;i<13;i++) sample[i]=array.optInt(i,-1);
        performance=sample;performanceTime=now;
    }
    private String remoteEncoder="";
    private double reportTime,rttTime,averageRtt=Double.NaN;
    private long lastFrameId;
    private int width,height;
    private final ArrayDeque<Frame> frames=new ArrayDeque<>();
    static double now(){return System.nanoTime()/1_000_000_000.0;}
    synchronized void receiveRemoteEncoder(String encoder){remoteEncoder=encoder;}
    synchronized void receive(Report value,double now){
        report=value;reportTime=now;
        if(!Double.isFinite(value.rtt)||value.rtt<0||value.rtt>2000)return;
        averageRtt=Double.isFinite(averageRtt)&&now-rttTime<3?averageRtt+.25*(value.rtt-averageRtt):value.rtt;rttTime=now;
    }
    synchronized void frame(long id,double latency,int width,int height,double now){
        if(id<=lastFrameId||width<=0||height<=0)return;lastFrameId=id;this.width=width;this.height=height;
        // Native code validates clock calibration before adding local decode/render waits.
        // A valid but slow frame must not disappear just because its delay exceeds 5 s.
        prune(now);frames.addLast(new Frame(now,Double.isFinite(latency)&&latency>=0?latency:Double.NaN));
        while(frames.size()>240)frames.removeFirst();
    }
    synchronized void resetVideo(){performance=null;frames.clear();width=height=0;}
    synchronized Snapshot snapshot(double now){
        prune(now);double total=0;int count=0;
        for(Frame frame:frames)if(Double.isFinite(frame.latency)){total+=frame.latency;count++;}
        Snapshot result=new Snapshot(now-reportTime<3?report:null,frames.size(),width,height,count==0?Double.NaN:total/count,now-rttTime<3?averageRtt:Double.NaN,remoteEncoder,report==null?"":report.decoder);
        if(now-performanceTime<3)result.performance=performance;
        if(frames.size()>1){
            double[] gaps=new double[frames.size()-1];int i=0;
            double prev=Double.NaN;
            for(Frame f:frames){
                if(Double.isFinite(prev))gaps[i++]=(f.time-prev)*1000;
                prev=f.time;
            }
            java.util.Arrays.sort(gaps);
            result.p95Gap=gaps[(int)Math.ceil(gaps.length*.95)-1];
            result.maxGap=gaps[gaps.length-1];
        }
        return result;
    }
    private void prune(double now){while(!frames.isEmpty()&&now-frames.peekFirst().time>=1)frames.removeFirst();}
    static String bitrate(long value){return value<0?"—":value>=1_000_000?String.format(Locale.ROOT,"%.1f Mbps",value/1_000_000.0):value>=1000?String.format(Locale.ROOT,"%.0f Kbps",value/1000.0):value+" bps";}
    static String loss(double value){return Double.isFinite(value)&&value>=0?String.format(Locale.ROOT,"%.1f%%",value*100):"—";}
    static String latency(double value){return !Double.isFinite(value)||value<0?"—":value<1?"<1 ms":String.format(Locale.ROOT,"%.0f ms",value);}
}
