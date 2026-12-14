import com.luka.carplay.coverart.CoverArt;
import com.luka.carplay.bus.CarplayBus;
import java.lang.reflect.Field;

public class CoverArtClearTest {
    private static int calls;
    private static void require(boolean okay) { if (!okay) throw new AssertionError(); }
    private static void event(CoverArt art,String text) throws Exception {
        byte[] bytes=text.getBytes("UTF-8");art.onFrame(CarplayBus.EVT_COVERART,0,bytes,bytes.length);
    }
    public static void main(String[] args) throws Exception {
        CoverArt art=CoverArt.getInstance();
        Field running=CoverArt.class.getDeclaredField("running");running.setAccessible(true);running.setBoolean(art,true);
        Field callback=CoverArt.class.getDeclaredField("callback");callback.setAccessible(true);
        callback.set(art,new CoverArt.Callback() {
            public void onNewCoverArt(String path,int id) {
                calls++;require(id==art.getArtId()&&path.equals(art.getPath()));
            }
        });
        event(art,"crc:n:123\npath:s:"+CoverArt.COVERART_PATH+"\n");
        require(calls==1&&art.hasCoverArt());
        event(art,"crc:n:0\npath:s:\n");require(calls==1&&art.hasCoverArt());
        event(art,"crc:n:0\nclear:n:1\npath:s:\n");
        require(calls==2&&!art.hasCoverArt()&&art.getArtId()==0&&art.getPath().length()==0);
        event(art,"crc:n:0\nclear:n:1\npath:s:\n");require(calls==2);
        event(art,"crc:n:123\npath:s:"+CoverArt.COVERART_PATH+"\n");require(calls==3&&art.hasCoverArt());
        /* Wired CarPlay label normalization: control chars and >255-byte UTF-8 CJK / surrogate boundary. */
        event(art,"crc:n:456\npath:s:/tmp/cover_456.png\ntitle:s:Line 1 Line 2\nartist:s:Art ist\n");
        require(art.matches("Line 1\nLine 2","Art\tist"));
        require(art.matches("Line 1\rLine 2","Art\u007fist"));
        require(!art.matches("Other","Art\tist"));
        StringBuffer cjk90 = new StringBuffer();
        StringBuffer cjk85 = new StringBuffer();
        for (int i = 0; i < 90; i++) {
            cjk90.append('\u3042');
            if (i < 85) cjk85.append('\u3042');
        }
        event(art,"crc:n:789\npath:s:/tmp/cover_789.png\ntitle:s:"+cjk85.toString()+"\nartist:s:JP\n");
        require(art.matches(cjk90.toString(),"JP"));
        StringBuffer ascii252 = new StringBuffer();
        for (int i = 0; i < 252; i++) ascii252.append('a');
        String withEmoji = ascii252.toString() + "\uD83C\uDFB5"; /* 252 + 4 = 256 UTF-8 bytes */
        event(art,"crc:n:790\npath:s:/tmp/cover_790.png\ntitle:s:"+ascii252.toString()+"\nartist:s:E\n");
        require(art.matches(withEmoji,"E"));
        System.out.println("Cover art explicit empty update, CRC reset, duplicate, wired label normalization and coherent callback PASS");
    }
}
