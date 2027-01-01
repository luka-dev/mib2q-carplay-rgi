package com.luka.carplay.input;

import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.core.CarPlayAudioFocusPolicy;
import de.audi.app.media.IMediaTerminal;
import de.audi.app.media.evo.source.SourceHMIHandler;
import de.audi.app.media.evo.source.ToggleSourceHandler;
import de.audi.app.media.source.ISourceSlot;
import de.audi.atip.hmi.model.HMIResourceLocator;
import de.audi.atip.hmi.modelaccess.ChoiceModelApp;
import de.audi.atip.hmi.modelaccess.ResourceLocatorModelApp;
import de.audi.atip.hmi.modelaccess.ResourceLocatorModelGUI;
import de.audi.atip.log.LogChannel;
import de.esolutions.fw.util.commons.job.DispatcherBase;
import java.lang.reflect.*;
import java.util.*;

/** The stock media source popup of each firmware, with CarPlay in its rotation. */
public final class MediaSourceCarPlayTest {
    private static HMIResourceLocator picture = new HMIResourceLocator(-1, null);
    /** Like the stock model: one object behind both views. */
    private static final Object icon = Proxy.newProxyInstance(ResourceLocatorModelApp.class.getClassLoader(),
        new Class[]{ ResourceLocatorModelApp.class, ResourceLocatorModelGUI.class }, new InvocationHandler() {
            public Object invoke(Object self, Method m, Object[] a) {
                if (m.getName().equals("getResourceLocator")) return picture;
                if (m.getName().equals("setResourceLocator") && a.length == 2) {
                    picture = new HMIResourceLocator(((Integer) a[0]).intValue(), (String) a[1]);
                }
                return value(m.getReturnType());
            }
        });
    private static ISourceSlot selected;
    private static String log = "";
    private static int terminalId;

    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what + " [icon=" + shown() + " log=" + log + "]");
    }

    private static Object value(Class type) {
        if (type == boolean.class) return Boolean.FALSE;
        if (type == int.class) return Integer.valueOf(0);
        if (type == long.class) return Long.valueOf(0L);
        return type.isInterface() ? stub(type) : null;
    }

    /** Answers everything with 0, false or another stub, except what the popup depends on. */
    private static Object stub(final Class type) {
        return Proxy.newProxyInstance(type.getClassLoader(), new Class[]{ type }, new InvocationHandler() {
            public Object invoke(Object self, Method m, Object[] a) {
                String n = m.getName();
                if (n.equals("equals")) return Boolean.valueOf(self == a[0]);
                if (n.equals("hashCode")) return Integer.valueOf(System.identityHashCode(self));
                if (n.equals("toString")) return type.getName();
                if (n.equals("getTerminalID")) return Integer.valueOf(terminalId);
                if (n.equals("getSelectedSlot")) return selected;
                if (n.equals("requestAudioFocus")) log += "focus ";
                if (n.equals("activateSource")) log += "activate ";
                if (m.getReturnType() == LogChannel.class) return quiet;
                if (m.getReturnType() == DispatcherBase.class) return null;
                return value(m.getReturnType());
            }
        });
    }

    private static final LogChannel quiet = new LogChannel() {
        public boolean isInfo() { return false; }
        public void log(int l, String s, Object a, Object b, Object c, Object d, long e, long f, long g, int h, Throwable t) { }
        public void log(int l, int s, Object a, Object b, Object c, Object d, long e, long f, long g, int h, Throwable t) { }
    };

    /** The popup has been away for long enough. */
    private static void gone() throws Exception {
        set(MediaSourceCarPlay.class, "goneSinceMs",
            Long.valueOf(System.currentTimeMillis() - MediaSourceCarPlay.GONE_MS));
    }

    private static ISourceSlot slot(final String name) {
        return (ISourceSlot) Proxy.newProxyInstance(ISourceSlot.class.getClassLoader(), new Class[]{ ISourceSlot.class },
            new InvocationHandler() {
                public Object invoke(Object self, Method m, Object[] a) {
                    String n = m.getName();
                    if (n.equals("getLoadingIcon") || n.equals("toString")) return name;
                    if (n.equals("equals")) return Boolean.valueOf(self == a[0]);
                    if (n.equals("hashCode")) return Integer.valueOf(name.hashCode());
                    return value(m.getReturnType());
                }
            });
    }

    private static final ChoiceModelApp timer = (ChoiceModelApp) Proxy.newProxyInstance(
        ChoiceModelApp.class.getClassLoader(), new Class[]{ ChoiceModelApp.class }, new InvocationHandler() {
            public Object invoke(Object self, Method m, Object[] a) {
                if (m.getName().equals("fireEvent")) log += "close ";
                if (m.getName().equals("setValue") && ((Integer) a[0]).intValue() == -1) log += "timer ";
                return value(m.getReturnType());
            }
        });

    /** The stock class with its models and source list supplied; its popup code is untouched. */
    private static final class Popup extends ToggleSourceHandler {
        Popup() { super((IMediaTerminal) stub(IMediaTerminal.class)); }
        public ChoiceModelApp getChoiceModel(int id) { return timer; }
        public ResourceLocatorModelApp getResourceLocatorModel(int id) { return (ResourceLocatorModelApp) icon; }
        public boolean isSlotPlayable(ISourceSlot s) { return true; }
        void open() { log = ""; actionProxyCallPerformed(33, null); }
        void tap() { log = ""; actionProxyCallPerformed(34, null); }
        void choose(int model) { log = ""; keyTyped(model, 0, terminalId); }
    }

    private static String shown() {
        String uri = picture.getResourceURI();
        return uri == null && picture.getResourceID() == MediaSourceCarPlay.ICON_FALLBACK
            ? "carplay" : MediaSourceCarPlay.ICON_PATH.equals(uri) ? "carplay" : uri;
    }

    private static String round(Popup p, int taps) {
        p.open();
        String s = shown();
        for (int i = 0; i < taps; i++) { p.tap(); s += " " + shown(); }
        return s;
    }

    private static void set(Class c, String name, Object v) throws Exception {
        Field f = c.getDeclaredField(name);
        f.setAccessible(true);
        f.set(null, v);
    }

    private static sun.misc.Unsafe unsafe() throws Exception {
        Field f = sun.misc.Unsafe.class.getDeclaredField("theUnsafe");
        f.setAccessible(true);
        return (sun.misc.Unsafe) f.get(null);
    }

    private static void sources(Popup p, ISourceSlot[] slots) throws Exception {
        Field f = ToggleSourceHandler.class.getSuperclass().getDeclaredField("sources");
        f.setAccessible(true);
        f.set(p, new ArrayList(Arrays.asList(slots)));
    }

    public static void main(String[] args) throws Exception {
        final String[] url = { null };
        final int[] music = { 0 };
        ConsoleKeyCarPlay.setUrlRequester(new ConsoleKeyCarPlay.UrlRequester() {
            public void open(String u) { url[0] = u; log += "carplay "; }
        });
        ConsoleKeyCarPlay.setMusicReturner(new ConsoleKeyCarPlay.MusicReturner() {
            public void returnMusic() { music[0]++; }
        });
        Field keys = ConsoleKeyCarPlay.class.getDeclaredField("installed");
        keys.setAccessible(true);
        ((Object[]) keys.get(null))[ConsoleKeyCarPlay.KEY_MEDIA] =
            new ConsoleKeyCarPlay.Wrapper(null, ConsoleKeyCarPlay.KEY_MEDIA, null);
        int[] actions = { 0, 0, 2, ConsoleKeyCarPlay.ACTION_MEDIA, 5, 4 };
        set(CarPlaySettingsUi.class, "currentKeyActions", actions);

        ISourceSlot usb = slot("usb"), bt = slot("bt"), sd = slot("sd");
        Popup p = new Popup();
        sources(p, new ISourceSlot[]{ usb, bt, sd });
        selected = bt;

        check("bt sd usb bt sd".equals(round(p, 4)), "stock rotation without CarPlay: " + round(p, 4));

        set(CarPlayApp.class, "active", Boolean.TRUE);
        String r = round(p, 9);
        check("bt carplay sd usb bt carplay sd usb bt carplay".equals(r), "CarPlay after the current source: " + r);
        check(log.equals("timer "), "the timer starts again on CarPlay");
        p.choose(MediaSourceCarPlay.MODEL_TIMER);
        check(log.equals("close carplay ") && "media:".equals(url[0]) && music[0] == 1,
            "timer on CarPlay opens it with the music, stock activates nothing");
        round(p, 1);
        p.choose(MediaSourceCarPlay.MODEL_KNOB);
        check(log.equals("close carplay ") && music[0] == 2, "knob on CarPlay");

        /* A stock source is still activated by the stock code: audio focus first. */
        round(p, 2);
        check("sd".equals(shown()), "past CarPlay");
        try { p.choose(MediaSourceCarPlay.MODEL_TIMER); } catch (NullPointerException noDispatcher) { }
        check(log.equals("focus ") && music[0] == 2, "stock activation");
        p.open();
        check("bt".equals(shown()), "reopened on the active source");
        try { p.choose(MediaSourceCarPlay.MODEL_TIMER); } catch (NullPointerException noDispatcher) { }
        check(log.equals("focus "), "one tap stays with the current source");

        /* A MEDIA hold over CarPlay: Media comes up without the audio, the popup starts on CarPlay. */
        SourceHMIHandler media = (SourceHMIHandler) unsafe().allocateInstance(SourceHMIHandler.class);
        java.lang.reflect.Field term = SourceHMIHandler.class.getSuperclass().getDeclaredField("mediaTerminal");
        unsafe().putObject(media, unsafe().objectFieldOffset(term), stub(IMediaTerminal.class));
        java.lang.reflect.Field lg = SourceHMIHandler.class.getSuperclass().getDeclaredField("logger");
        unsafe().putObject(media, unsafe().objectFieldOffset(lg), stub(lg.getType()));
        java.lang.reflect.Field mx = SourceHMIHandler.class.getDeclaredField("mutex");
        unsafe().putObject(media, unsafe().objectFieldOffset(mx), new Object());
        log = ""; media.actionProxyCallPerformed(1001, null);
        check(log.equals("focus "), "without a hold Media takes the audio");
        MediaSourceCarPlay.beginSelection(true);
        log = ""; media.actionProxyCallPerformed(1001, null);
        check(log.equals(""), "after a hold it does not");
        check(MediaSourceCarPlay.checkSelection(200011), "Media's own screen before the popup");
        r = round(p, 9);
        check("carplay bt sd usb carplay bt sd usb carplay bt".equals(r), "CarPlay first, then the last source: " + r);
        round(p, 0); url[0] = null;
        check(MediaSourceCarPlay.checkSelection(200070), "popup is up");
        int musicBefore = music[0];
        p.choose(MediaSourceCarPlay.MODEL_TIMER);
        check(log.equals("close ") && url[0] == null && music[0] == musicBefore, "nothing chosen: back to CarPlay as it was");
        check(!MediaSourceCarPlay.checkSelection(200011) && log.equals("close "), "selection is over");
        log = ""; media.actionProxyCallPerformed(1001, null);
        check(log.equals("focus "), "the next visit is stock again");

        MediaSourceCarPlay.beginSelection(false);
        media.actionProxyCallPerformed(1001, null);
        round(p, 0); p.choose(MediaSourceCarPlay.MODEL_TIMER);
        check(log.equals("close carplay "), "held in another screen: CarPlay opens");

        MediaSourceCarPlay.beginSelection(true);
        media.actionProxyCallPerformed(1001, null);
        round(p, 1);
        try { p.choose(MediaSourceCarPlay.MODEL_TIMER); } catch (NullPointerException noDispatcher) { }
        check(log.equals("focus "), "the source Media played last is chosen");

        MediaSourceCarPlay.beginSelection(true);
        media.actionProxyCallPerformed(1001, null);
        round(p, 1); log = "";
        check(MediaSourceCarPlay.checkSelection(200011) && MediaSourceCarPlay.checkSelection(200070)
            && MediaSourceCarPlay.checkSelection(200011) && log.equals(""), "a look before the popup is on the screen");
        gone();
        check(!MediaSourceCarPlay.checkSelection(200011) && log.equals("focus "), "popup left for the player: it gets the audio");
        MediaSourceCarPlay.beginSelection(true);
        media.actionProxyCallPerformed(1001, null);
        round(p, 1); log = "";
        check(MediaSourceCarPlay.checkSelection(46), "not yet"); gone();
        check(!MediaSourceCarPlay.checkSelection(46) && log.equals(""), "popup left for the menu: nothing");
        check("bt carplay sd".equals(round(p, 2)), "an ordinary popup afterwards");

        /* USB took the audio all the same: CarPlay is opened with the music. */
        MediaSourceCarPlay.beginSelection(true);
        media.actionProxyCallPerformed(1001, null);
        round(p, 0);
        set(CarPlayAudioFocusPolicy.class, "focusApp", Integer.valueOf(2));
        p.choose(MediaSourceCarPlay.MODEL_TIMER);
        set(CarPlayAudioFocusPolicy.class, "focusApp", Integer.valueOf(-1));
        check(log.equals("close carplay "), "the music is started again");

        /* One source only, and none at all. */
        MediaSourceCarPlay.beginSelection(true);
        sources(p, new ISourceSlot[]{ usb });
        selected = usb;
        r = round(p, 3);
        check("carplay usb carplay usb".equals(r), "hold, single source: " + r);
        MediaSourceCarPlay.beginSelection(true);
        sources(p, new ISourceSlot[0]);
        selected = null;
        r = round(p, 2);
        check("carplay carplay carplay".equals(r), "hold, no source: " + r);
        p.choose(MediaSourceCarPlay.MODEL_TIMER);

        sources(p, new ISourceSlot[]{ usb });
        selected = usb;
        r = round(p, 3);
        check("usb carplay usb carplay".equals(r), "single source: " + r);
        sources(p, new ISourceSlot[0]);
        selected = null;
        p.open(); p.tap();
        check("carplay".equals(shown()), "no source");
        p.choose(MediaSourceCarPlay.MODEL_TIMER);
        check(log.equals("close carplay "), "no source, CarPlay chosen");

        /* MEDIA mapped to something else: this entry still means the music. */
        sources(p, new ISourceSlot[]{ usb, bt });
        selected = usb;
        actions[ConsoleKeyCarPlay.KEY_MEDIA] = ConsoleKeyCarPlay.ACTION_OFF;
        round(p, 1); p.choose(MediaSourceCarPlay.MODEL_TIMER);
        check("nowplaying:".equals(url[0]), "MEDIA key off: " + url[0]);

        /* CarPlay goes away while it is shown: nothing is switched, the popup closes. */
        round(p, 1);
        set(CarPlayApp.class, "active", Boolean.FALSE);
        p.choose(MediaSourceCarPlay.MODEL_TIMER);
        check(log.equals("close "), "CarPlay gone");
        set(CarPlayApp.class, "active", Boolean.TRUE);
        round(p, 1);
        set(CarPlayApp.class, "active", Boolean.FALSE);
        p.tap();
        check("bt".equals(shown()), "tap goes on to the next stock source");
        set(CarPlayApp.class, "active", Boolean.TRUE);
        terminalId = 1;
        check("usb bt usb".equals(round(p, 2)), "rear unit stays stock");
        System.out.println("MediaSourceCarPlay: rotation, choice, single source, CarPlay gone PASS");
    }
}
