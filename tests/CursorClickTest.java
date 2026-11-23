import com.luka.carplay.input.CursorPad;
import de.audi.app.terminalmode.ITerminalModeConfiguration;
import de.audi.app.terminalmode.dsi.carplay.DSICarplaySafe;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.HMIService;
import de.audi.atip.hmi.event.EventDispatcher;
import de.audi.atip.hmi.event.RunnableEvent;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import org.dsi.ifc.carplay.TouchEvent;

/** Exercises CursorPad DSI output, delayed click release, knobKey press/release, and stockInput hide. */
public class CursorClickTest {
    static <T> T mock(Class<T> type, InvocationHandler handler) {
        return type.cast(Proxy.newProxyInstance(type.getClassLoader(), new Class[]{type}, handler));
    }

    public static void main(String[] args) throws Exception {
        List<RunnableEvent> timers = new ArrayList<RunnableEvent>();
        List<String> contacts = new ArrayList<String>();
        EventDispatcher dispatcher = mock(EventDispatcher.class, (p, m, a) -> {
            timers.add((RunnableEvent)a[0]);
            return null;
        });
        HMIService hmi = mock(HMIService.class, (p, m, a) -> dispatcher);
        IFrameworkAccess fw = mock(IFrameworkAccess.class, (p, m, a) -> {
            if (m.getName().equals("getMonotonicTime")) return Long.valueOf(1000L);
            return hmi;
        });
        ITerminalModeConfiguration config = mock(ITerminalModeConfiguration.class, (p, m, a) -> {
            if (m.getReturnType() == boolean.class) return Boolean.FALSE;
            if (m.getName().startsWith("getScreenOffset")) return Integer.valueOf(0);
            return Integer.valueOf(m.getName().equals("getWindowResolutionY") ? 480 : 1024);
        });
        DSICarplaySafe dsi = mock(DSICarplaySafe.class, (p, m, a) -> {
            if (!m.getName().equals("postTouchEvent") || !a[0].equals(Integer.valueOf(1)))
                throw new AssertionError(m);
            TouchEvent t = ((TouchEvent[])a[2])[0];
            contacts.add(a[1] + "/" + t.getX() + "/" + t.getY());
            return null;
        });
        Constructor<CursorPad> ctor = CursorPad.class.getDeclaredConstructor(
            IFrameworkAccess.class, ITerminalModeConfiguration.class, DSICarplaySafe.class);
        ctor.setAccessible(true);
        CursorPad pad = ctor.newInstance(fw, config, dsi);

        /* Direct click + stale-timer protection. */
        pad.click(60, 80);
        if (!contacts.equals(Arrays.asList("1/60/80"))) throw new AssertionError(contacts);
        pad.click(90, 100);
        timers.get(0).dispatch();
        if (contacts.size() != 3) throw new AssertionError("stale timer released next click");
        timers.get(1).dispatch();
        if (!contacts.equals(Arrays.asList("1/60/80", "0/60/80", "1/90/100", "0/90/100")))
            throw new AssertionError(contacts);

        /* knobKey when hidden must NOT consume DDS_SELECT. */
        Field fCur = CursorPad.class.getDeclaredField("current");
        fCur.setAccessible(true);
        fCur.set(null, pad);
        if (CursorPad.knobKey(dsi, true)) throw new AssertionError("knobKey consumed press while hidden");

        /* stockInput immediately hides visible cursor and cancels active gesture. */
        Field fVis = CursorPad.class.getDeclaredField("visible");
        fVis.setAccessible(true);
        fVis.setBoolean(pad, true);
        CursorPad.stockInput(dsi);
        if (fVis.getBoolean(pad)) throw new AssertionError("stockInput did not immediately hide cursor");
        fCur.set(null, null);

        System.out.println("CursorClickTest PASS (DSI press, scheduled release, rapid retap, knobKey gate, instant stockInput hide)");
    }
}
