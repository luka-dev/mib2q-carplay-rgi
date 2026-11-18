import com.luka.carplay.input.PadGestures;
import java.util.ArrayList;
import java.util.Random;

public final class PadGesturesTest implements PadGestures.Output {
    final ArrayList<int[]> events = new ArrayList<int[]>();
    final PadGestures pad = new PadGestures(1024, 480, 1024, false, this);
    int previous;
    public void touch(int count, int x, int y, int bx, int by, boolean pair) {
        check(x >= 0 && x < 1024 && y >= 0 && y < 480, "outside video");
        if (pair) check(bx > x && bx < 1024 && by == y, "bad pinch contacts");
        check(count == 0 ? previous != 0 && pair == (previous == 2)
            : previous == 0 || count == previous, "contact lifecycle");
        previous = count;
        events.add(new int[]{count,x,y,bx,by});
    }
    static void check(boolean value, String label) { if (!value) throw new AssertionError(label); }
    void sample(int count, int x, int y, int distance, long t) {
        pad.sample(count,x,y,distance,false,t);
    }
    void test() {
        sample(1,400,400,0,1); sample(0,400,400,0,100);
        check(events.size() == 2 && events.get(0)[0] == 1 && events.get(0)[1] == 512, "tap");
        events.clear();
        sample(1,400,400,0,200); sample(1,600,425,0,220); sample(0,600,425,0,240);
        check(events.isEmpty() && pad.x() == 712 && pad.y() == 265, "relative hover");
        sample(1,200,900,0,300); sample(0,200,900,0,700);
        check(events.isEmpty() && pad.x() == 712, "long touch");
        sample(2,300,300,100,800); sample(2,300,303,104,810);
        check(events.isEmpty(), "two-finger jitter");
        sample(2,100,305,105,820); sample(1,100,305,0,840); sample(0,100,305,0,850);
        check(events.size() == 3 && events.get(0)[0] == 1 && events.get(1)[1] == 512
            && events.get(2)[0] == 0, "swipe and trailing finger");
        events.clear();
        sample(1,400,400,0,900); sample(2,400,400,120,910); sample(2,401,400,200,920);
        sample(2,400,400,80,930); pad.cancel(); sample(0,400,400,0,940);
        check(events.size() == 4 && events.get(0)[0] == 2 && events.get(3)[0] == 0, "pinch lifecycle");
        check(span(1) > span(0) && span(2) < span(0), "outward / inward pinch");
        events.clear();
        pad.sample(1,100,100,0,true,1000); sample(1,160,100,0,1010); sample(0,160,100,0,1020);
        check(events.isEmpty(), "palm generated tap");
        Random r = new Random(1316);
        for (int i=0; i<30000; i++) {
            pad.sample(r.nextInt(4), r.nextInt(1100)-20, r.nextInt(1100)-20,
                r.nextInt(1200), r.nextInt(37)==0, 1100L + i*15);
            if (i % 71 == 0) pad.cancel();
        }
        sample(0,0,0,0,500000);
        check(previous == 0, "stuck contact after fuzz");
    }
    int span(int i) { return events.get(i)[3] - events.get(i)[1]; }
    static void dock(boolean right) {
        PadGesturesTest t = new PadGesturesTest();
        PadGestures p = new PadGestures(1024,480,1024,right,t);
        p.sample(1,512,240,0,false,0);
        int target = right ? 984 : 40;
        p.sample(1,target,150,0,false,30);
        int sx = p.x(), sy = p.y();
        check((right ? sx > target : sx < target) && sy < 150, "dock attraction");
        p.sample(0,target,150,0,false,60);
        p.sample(1,350,300,0,false,100); p.sample(0,350,300,0,false,140);
        check(t.events.get(0)[1] == sx && t.events.get(0)[2] == sy, "dock tap drifted");
    }
    public static void main(String[] args) {
        new PadGesturesTest().test(); dock(false); dock(true);
        System.out.println("PadGesturesTest PASS (tap, hover, hold, dock L/R, scroll, pinch, cancellation, 30000 samples)");
    }
}
