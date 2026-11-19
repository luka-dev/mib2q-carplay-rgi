import com.luka.carplay.input.PadGestures;
import java.util.ArrayList;
import java.util.Random;

public final class PadGesturesTest implements PadGestures.Output {
    final ArrayList<int[]> events = new ArrayList<int[]>();
    final PadGestures pad = new PadGestures(1024, 480, 1024, false, this);
    int previous;
    boolean pairAvailable = true;
    public boolean hasPairInput() { return pairAvailable; }
    public void touch(int count, int x, int y, int bx, int by, boolean pair) {
        check(x >= 0 && x < 1024 && y >= 0 && y < 480, "outside video");
        if (pair) check(bx >= 0 && bx < 1024 && by >= 0 && by < 480, "second contact outside video");
        check(count == 0 ? previous != 0 && pair == (previous == 2)
            : previous == 0 || count == previous, "contact lifecycle");
        previous = count;
        events.add(new int[]{count,x,y,bx,by});
    }
    public void click(int x, int y) {
        touch(1,x,y,0,0,false);
        touch(0,x,y,0,0,false);
    }
    static void check(boolean value, String label) { if (!value) throw new AssertionError(label); }
    void sample(int count, int x, int y, int distance, long t) {
        pad.sample(count,x,y,distance,0,false,t);
    }
    void test() {
        sample(1,400,400,0,1); sample(0,400,400,0,100);
        check(events.size() == 2 && events.get(0)[0] == 1 && events.get(0)[1] == 512, "tap");
        pad.hardwareTap(105);
        check(events.size() == 2, "classified event repeated the raw tap");
        pad.hardwareTap(501);
        check(events.size() == 4, "standalone MU1316 TAPPED");
        sample(1,400,400,0,550); pad.hardwareTap(560); sample(0,400,400,0,580);
        check(events.size() == 6, "classified tap before release duplicated");
        events.clear();
        sample(1,400,400,0,200); sample(1,600,425,0,220); sample(0,600,425,0,240);
        check(events.isEmpty() && pad.x() == 712 && pad.y() == 265, "relative hover");
        sample(1,200,900,0,300); sample(0,200,900,0,700);
        check(events.isEmpty() && pad.x() == 712, "long touch");
        sample(2,300,300,70,800);
        check(events.size() == 1 && events.get(0)[0] == 2 && span(0) == 200, "immediate pair");
        sample(2,301,300,70,810);
        check(events.size() == 2 && events.get(1)[1] == events.get(0)[1]+1, "one pixel pan");
        sample(2,301,300,70,820);
        check(events.size() == 2, "duplicate pair");
        sample(2,301,300,84,830);
        check(span(2) > span(1) && events.get(2)[0] == 2, "pan to zoom interrupted");
        pad.sample(2,310,310,70,60,false,840);
        int[] vertical = events.get(3);
        check(vertical[1] == vertical[3] && Math.abs(vertical[2]-vertical[4]) == 200, "vertical pair");
        pad.sample(2,310,310,70,119,false,850);
        int[] before = events.get(4);
        pad.sample(2,310,310,70,0,false,860);
        int[] after = events.get(5);
        check(Math.abs(before[1]-after[1]) <= 1 && Math.abs(before[2]-after[2]) <= 4,
            "slots swapped on angle wrap");
        sample(2,0,310,400,870);
        sample(2,0,310,500,880);
        int[] edge = events.get(events.size()-1);
        check(edge[1] == 0 || edge[3] == 0, "expected screen edge");
        for (int[] e : events) check(e[0] == 2, "spurious lift at edge or gesture transition");
        int size = events.size();
        sample(1,100,305,0,890); sample(0,100,305,0,900); pad.hardwareTap(901);
        check(events.size() == size+1 && events.get(size)[0] == 0, "trailing finger clicked");
        events.clear();
        sample(2,300,300,0,910); check(events.isEmpty(),"unlocated pair pressed");
        sample(2,300,300,70,920); sample(2,310,300,0,930);
        check(events.size()==2 && span(1)==span(0), "missing span lost held geometry");
        pad.cancel(); sample(0,0,0,0,940);
        check(previous==0, "cancellation left contacts down");
        events.clear();
        pad.sample(1,100,100,0,0,true,1000); sample(1,160,100,0,1010); sample(0,160,100,0,1020);
        check(events.isEmpty(), "palm generated tap");
        pairAvailable = false;
        sample(2,300,300,80,1030); sample(2,325,300,80,1040);
        pairAvailable = true;
        sample(2,330,300,140,1050); sample(0,0,0,0,1060);
        check(events.size()==4 && events.get(0)[0]==1 && events.get(2)[0]==1 && previous==0,
            "missing-device DSI drag switched devices midgesture");
        Random r = new Random(1316);
        for (int i=0; i<30000; i++) {
            pad.sample(r.nextInt(4), r.nextInt(1100)-20, r.nextInt(1100)-20,
                r.nextInt(1200), r.nextInt(241)-120, r.nextInt(37)==0, 1100L + i*15);
            if (i % 71 == 0) pad.cancel();
        }
        sample(0,0,0,0,500000);
        check(previous == 0, "stuck contact after fuzz");
    }
    int span(int i) { return events.get(i)[3] - events.get(i)[1]; }
    static void dock(boolean right) {
        PadGesturesTest t = new PadGesturesTest();
        PadGestures p = new PadGestures(1024,480,1024,right,t);
        p.sample(1,512,240,0,0,false,0);
        int target = right ? 984 : 40;
        p.sample(1,target,150,0,0,false,30);
        int sx = p.x(), sy = p.y();
        check((right ? sx > target : sx < target) && sy < 150, "dock attraction");
        p.sample(0,target,150,0,0,false,60);
        p.sample(1,350,300,0,0,false,100); p.sample(0,350,300,0,0,false,140);
        check(t.events.get(0)[1] == sx && t.events.get(0)[2] == sy, "dock tap drifted");
    }
    public static void main(String[] args) {
        new PadGesturesTest().test(); dock(false); dock(true);
        System.out.println("PadGesturesTest PASS (tap, hover, hold, dock L/R, scroll, pinch, cancellation, 30000 samples)");
    }
}
