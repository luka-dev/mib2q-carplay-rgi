import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.input.ConsoleKeyCarPlay;
import com.luka.carplay.telephony.CarPlayDisclaimerSkip;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.IHMIServiceApp;
import de.audi.atip.hmi.model.ButtonListener;
import de.audi.atip.hmi.modelaccess.ChoiceModelApp;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;

/* Per-key console mapping: actions and their URLs (never "music:" / UI_MEDIA 4), defaults carried
 * over from the two old switches, the press / hold decision, and the button wrapper and BACK
 * paths with CarPlay active. */
public final class ConsoleKeyCarPlayTest {
    private static final int MENU = ConsoleKeyCarPlay.KEY_MENU, BACK = ConsoleKeyCarPlay.KEY_BACK,
        NAV = ConsoleKeyCarPlay.KEY_NAV, MEDIA = ConsoleKeyCarPlay.KEY_MEDIA,
        TEL = ConsoleKeyCarPlay.KEY_TEL, RADIO = ConsoleKeyCarPlay.KEY_RADIO;
    private static final int OFF = ConsoleKeyCarPlay.ACTION_OFF, HOME = ConsoleKeyCarPlay.ACTION_HOME,
        MAPS = ConsoleKeyCarPlay.ACTION_MAPS, PLAYER = ConsoleKeyCarPlay.ACTION_MEDIA,
        NOWPLAYING = ConsoleKeyCarPlay.ACTION_NOWPLAYING, PHONE = ConsoleKeyCarPlay.ACTION_PHONE;
    private static String lastUrl;
    private static int lastUi;
    private static String stockLog = "";

    /** CarPlayApp.WirelessState of a wireless session. */
    private static Object wirelessState(Boolean established) throws Exception {
        java.lang.reflect.Constructor c = Class.forName("com.luka.carplay.core.CarPlayApp$WirelessState")
            .getDeclaredConstructor(new Class[]{ boolean.class, boolean.class, String.class });
        c.setAccessible(true);
        return c.newInstance(new Object[]{ Boolean.TRUE, established, null });
    }

    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    private static void set(Class c, String field, Object value) throws Exception {
        Field f = c.getDeclaredField(field);
        f.setAccessible(true);
        f.set(null, value);
    }

    private static void backdate(Object wrapper, long ms) throws Exception {
        Field f = wrapper.getClass().getDeclaredField("pressMs");
        f.setAccessible(true);
        f.setLong(wrapper, f.getLong(wrapper) - ms);
    }

    private static IFrameworkAccess fakeFramework(final int[] choice4095, final int[] flips, final boolean[] failGet) {
        final ChoiceModelApp model = (ChoiceModelApp) Proxy.newProxyInstance(
            ChoiceModelApp.class.getClassLoader(),
            new Class[]{ ChoiceModelApp.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method m, Object[] args) {
                    String n = m.getName();
                    if ("getValue".equals(n)) return Integer.valueOf(choice4095[0]);
                    if ("setValue".equals(n)) {
                        choice4095[0] = ((Integer) args[0]).intValue();
                        flips[0]++;
                        return null;
                    }
                    return null;
                }
            });
        final IHMIServiceApp app = (IHMIServiceApp) Proxy.newProxyInstance(
            IHMIServiceApp.class.getClassLoader(),
            new Class[]{ IHMIServiceApp.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method m, Object[] args) {
                    if ("getChoiceModel".equals(m.getName()) && ((Integer) args[0]).intValue() == 4095) {
                        if (failGet[0]) throw new RuntimeException("transient hmi failure");
                        return model;
                    }
                    return null;
                }
            });
        return (IFrameworkAccess) Proxy.newProxyInstance(
            IFrameworkAccess.class.getClassLoader(),
            new Class[]{ IFrameworkAccess.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method m, Object[] args) {
                    if ("getHmiServiceApp".equals(m.getName())) return app;
                    return null;
                }
            });
    }

    /** One press whose release the HMI delivers only after the hold time. */
    private static void lateTap(ButtonListener key, int model) throws Exception {
        lastUrl = null; stockLog = "";
        key.keyPressed(model, 20, 0); key.keyTyped(model, 20, 0);
        Thread.sleep(ConsoleKeyCarPlay.HOLD_MS + 80L);
        key.keyReleased(model, 20, 0);
    }

    private static void session(boolean active, boolean established, long edgeAgeMs) throws Exception {
        set(CarPlayApp.class, "active", Boolean.valueOf(active));
        set(CarPlayApp.class, "wirelessState", wirelessState(Boolean.valueOf(established)));
        set(CarPlayApp.class, "sessionEdgeMs", Long.valueOf(System.currentTimeMillis() - edgeAgeMs));
    }

    /** While CarPlay starts, a MEDIA / RADIO tap must never reach the stock listener's keyTyped:
     *  it opens MMI Media / Radio, which takes audio focus and pauses the iPhone. */
    private static void testStartingSession(Constructor make, ButtonListener stock) throws Exception {
        set(CarPlaySettingsUi.class, "currentKeyActions", new int[]{ HOME, MAPS, MAPS, PLAYER, PHONE, NOWPLAYING });
        ButtonListener media = (ButtonListener) make.newInstance(new Object[]{ stock, Integer.valueOf(MEDIA), null });
        ButtonListener radio = (ButtonListener) make.newInstance(new Object[]{ stock, Integer.valueOf(RADIO), null });
        ButtonListener nav = (ButtonListener) make.newInstance(new Object[]{ stock, Integer.valueOf(NAV), null });

        session(true, false, 60000L);
        lateTap(media, 114);
        check("PR".equals(stockLog) && "media:".equals(lastUrl), "late MEDIA release while ACTIVATING: " + stockLog);
        session(true, true, 1000L);
        lateTap(media, 114);
        check("PR".equals(stockLog) && "media:".equals(lastUrl), "late MEDIA release just after ACTIVE: " + stockLog);
        lateTap(radio, 119);
        check("PR".equals(stockLog) && "nowplaying:".equals(lastUrl), "late RADIO release just after ACTIVE: " + stockLog);
        lateTap(nav, 116);
        check("PTR".equals(stockLog) && lastUrl == null, "NAV keeps its hold function while starting: " + stockLog);

        session(false, false, 50L);
        lastUrl = null; stockLog = "";
        media.keyPressed(114, 20, 0); media.keyTyped(114, 20, 0); media.keyReleased(114, 20, 0);
        check("PR".equals(stockLog) && "media:".equals(lastUrl), "MEDIA inside a device-state bounce: " + stockLog);
        session(false, false, 2000L);
        lastUrl = null; stockLog = "";
        media.keyPressed(114, 20, 0); media.keyTyped(114, 20, 0); media.keyReleased(114, 20, 0);
        check("PTR".equals(stockLog) && lastUrl == null, "MEDIA is stock once CarPlay is gone: " + stockLog);

        session(true, true, 60000L);
        lateTap(media, 114);
        check("PTR".equals(stockLog) && lastUrl == null, "held MEDIA is stock again after the start: " + stockLog);
        session(true, true, -3600000L);
        check(CarPlayApp.isStarting(), "clock set back keeps the start window");

        set(CarPlaySettingsUi.class, "currentKeyActions", new int[]{ HOME, MAPS, MAPS, OFF, PHONE, NOWPLAYING });
        session(true, true, 1000L);
        lastUrl = null; stockLog = "";
        media.keyPressed(114, 20, 0); media.keyTyped(114, 20, 0); media.keyReleased(114, 20, 0);
        check("PTR".equals(stockLog) && lastUrl == null, "MEDIA set to Off stays stock while starting");
        /* A car source key ends Auto-Play Music; a key that CarPlay takes does not. */
        com.luka.carplay.core.CarPlayAutoPlay auto = new com.luka.carplay.core.CarPlayAutoPlay();
        final int wait = com.luka.carplay.core.CarPlayAutoPlay.WAIT, done = com.luka.carplay.core.CarPlayAutoPlay.DONE;
        int gen = auto.arm(1000L);
        lateTap(radio, 119);
        check(auto.poll(gen, 1000L, true, false) == wait, "RADIO mapped to CarPlay keeps auto-play");
        lateTap(nav, 116);
        check(auto.poll(gen, 1000L, true, false) == wait, "stock NAV keeps auto-play");
        lateTap(media, 114);
        check(auto.poll(gen, 1000L, true, false) == done, "stock MEDIA ends auto-play");
        session(true, true, 60000L);
    }

    public static void main(String[] args) throws Exception {
        check(ConsoleKeyCarPlay.urlFor(OFF) == null && ConsoleKeyCarPlay.uiFor(OFF) == 0, "Off sends nothing");
        check("home:".equals(ConsoleKeyCarPlay.urlFor(HOME)), "Home url");
        check("maps:".equals(ConsoleKeyCarPlay.urlFor(MAPS)), "Maps url");
        check("media:".equals(ConsoleKeyCarPlay.urlFor(PLAYER)), "Media App url");
        check("nowplaying:".equals(ConsoleKeyCarPlay.urlFor(NOWPLAYING)), "Now Playing url");
        check("mobilephone:".equals(ConsoleKeyCarPlay.urlFor(PHONE)), "Phone url");
        check(ConsoleKeyCarPlay.uiFor(HOME) == 1 && ConsoleKeyCarPlay.uiFor(MAPS) == 3
                && ConsoleKeyCarPlay.uiFor(PLAYER) == 5 && ConsoleKeyCarPlay.uiFor(NOWPLAYING) == 5
                && ConsoleKeyCarPlay.uiFor(PHONE) == 2, "ui ids");
        for (int a = 0; a < ConsoleKeyCarPlay.ACTION_COUNT; a++) {
            check(!"music:".equals(ConsoleKeyCarPlay.urlFor(a)), "music: url on action " + a);
            check(ConsoleKeyCarPlay.uiFor(a) != 4, "UI_MEDIA on action " + a);
        }
        check(ConsoleKeyCarPlay.urlFor(-1) == null && ConsoleKeyCarPlay.urlFor(ConsoleKeyCarPlay.ACTION_COUNT) == null,
                "invalid action");

        check(ConsoleKeyCarPlay.keyOfModel(115) == MENU && ConsoleKeyCarPlay.keyOfModel(116) == NAV
                && ConsoleKeyCarPlay.keyOfModel(114) == MEDIA && ConsoleKeyCarPlay.keyOfModel(118) == TEL
                && ConsoleKeyCarPlay.keyOfModel(119) == RADIO, "button models");
        check(ConsoleKeyCarPlay.keyOfModel(0) == -1 && ConsoleKeyCarPlay.keyOfModel(117) == -1, "BACK has no model");

        /* Never-set keys: as the mod behaved before, and as the two old switches left it. */
        int[] fresh = { OFF, OFF, MAPS, PLAYER, PHONE, NOWPLAYING };
        int[] radioStock = { OFF, OFF, MAPS, NOWPLAYING, PHONE, OFF };
        for (int k = 0; k < ConsoleKeyCarPlay.KEY_COUNT; k++) {
            check(ConsoleKeyCarPlay.defaultAction(k, true, false) == fresh[k], "default of key " + k);
            check(ConsoleKeyCarPlay.defaultAction(k, true, true) == radioStock[k], "RADIO-stock default of key " + k);
            check(ConsoleKeyCarPlay.defaultAction(k, false, false) == OFF
                    && ConsoleKeyCarPlay.defaultAction(k, false, true) == OFF, "console keys off default of key " + k);
        }
        check(CarPlaySettingsUi.keyActionFromStored(0, MAPS) == MAPS, "unset keeps the default");
        check(CarPlaySettingsUi.keyActionFromStored(1, MAPS) == OFF, "stored Off wins over the default");
        check(CarPlaySettingsUi.keyActionFromStored(PHONE + 1, MAPS) == PHONE, "stored action");
        check(CarPlaySettingsUi.keyActionFromStored(99, MAPS) == MAPS && CarPlaySettingsUi.keyActionFromStored(-3, MAPS) == MAPS,
                "invalid stored value");

        check(ConsoleKeyCarPlay.onPress(OFF, true, true) == ConsoleKeyCarPlay.DO_STOCK, "Off is stock");
        check(ConsoleKeyCarPlay.onPress(MAPS, false, true) == ConsoleKeyCarPlay.DO_STOCK, "CarPlay off is stock");
        check(ConsoleKeyCarPlay.onPress(MAPS, true, true) == ConsoleKeyCarPlay.DO_WAIT, "hold option waits");
        check(ConsoleKeyCarPlay.onPress(MAPS, true, false) == ConsoleKeyCarPlay.DO_ACTION, "no hold option acts on press");
        check(ConsoleKeyCarPlay.onPress(77, true, false) == ConsoleKeyCarPlay.DO_STOCK, "invalid action is stock");
        check(ConsoleKeyCarPlay.onRelease(0) == ConsoleKeyCarPlay.DO_ACTION
                && ConsoleKeyCarPlay.onRelease(ConsoleKeyCarPlay.HOLD_MS - 1) == ConsoleKeyCarPlay.DO_ACTION, "short press");
        check(ConsoleKeyCarPlay.onRelease(ConsoleKeyCarPlay.HOLD_MS) == ConsoleKeyCarPlay.DO_STOCK, "held key");

        ConsoleKeyCarPlay.setUiRequester(null);
        ConsoleKeyCarPlay.setUrlRequester(null);
        check(!ConsoleKeyCarPlay.perform(PLAYER), "no requester");
        ConsoleKeyCarPlay.setUiRequester(new ConsoleKeyCarPlay.UiRequester() {
            public void open(int ui) { lastUi = ui; }
        });
        check(ConsoleKeyCarPlay.perform(PLAYER) && lastUi == 5 && lastUrl == null, "UI id fallback");
        check(!ConsoleKeyCarPlay.perform(OFF), "Off is not sent");
        ConsoleKeyCarPlay.setUrlRequester(new ConsoleKeyCarPlay.UrlRequester() {
            public void open(String url) { lastUrl = url; }
        });
        lastUi = 0;
        check(ConsoleKeyCarPlay.perform(PLAYER) && "media:".equals(lastUrl) && lastUi == 0, "URL requester preferred");
        check(ConsoleKeyCarPlay.perform(HOME) && "home:".equals(lastUrl), "Home goes to the requester");

        /* The wrapper around a stock listener, with CarPlay active and MENU = Home, NAV = Maps. */
        set(CarPlayApp.class, "active", Boolean.TRUE);
        set(CarPlaySettingsUi.class, "currentKeyActions", new int[]{ HOME, MAPS, MAPS, OFF, PHONE, NOWPLAYING });
        set(CarPlaySettingsUi.class, "currentKeyHold", Integer.valueOf(1));
        ButtonListener stock = new ButtonListener() {
            public void keyPressed(int id, int code, int terminal) { stockLog += "P"; }
            public void keyReleased(int id, int code, int terminal) { stockLog += "R"; }
            public void keyTyped(int id, int code, int terminal) { stockLog += "T"; }
            public void keyLongTyped(int id, int code, int terminal) { stockLog += "L"; }
        };
        Class wrapperClass = Class.forName("com.luka.carplay.input.ConsoleKeyCarPlay$Wrapper");
        Constructor make = wrapperClass.getDeclaredConstructors()[0];
        make.setAccessible(true);
        ButtonListener menu = (ButtonListener) make.newInstance(new Object[]{ stock, Integer.valueOf(MENU), null });
        ButtonListener media = (ButtonListener) make.newInstance(new Object[]{ stock, Integer.valueOf(MEDIA), null });

        lastUrl = null; stockLog = "";
        menu.keyPressed(115, 33, 0); menu.keyTyped(115, 33, 0);
        check(lastUrl == null && "P".equals(stockLog), "a waiting key does nothing on the press");
        menu.keyReleased(115, 33, 0);
        check("home:".equals(lastUrl) && "PR".equals(stockLog), "short MENU opens Home, stock never typed");

        lastUrl = null; stockLog = "";
        menu.keyPressed(115, 33, 0); menu.keyTyped(115, 33, 0);
        backdate(menu, ConsoleKeyCarPlay.HOLD_MS + 50);
        menu.keyReleased(115, 33, 0);
        check(lastUrl == null && "PTR".equals(stockLog), "held MENU does its car function once");

        lastUrl = null; stockLog = "";
        menu.keyPressed(115, 33, 0); menu.keyTyped(115, 33, 0);
        backdate(menu, ConsoleKeyCarPlay.HOLD_MS + 50);
        menu.keyLongTyped(115, 33, 0);
        menu.keyReleased(115, 33, 0);
        check(lastUrl == null && "PLR".equals(stockLog), "keyLongTyped while waiting suppresses duplicate typed on release");

        lastUrl = null; stockLog = "";
        media.keyPressed(114, 20, 0); media.keyTyped(114, 20, 0); media.keyReleased(114, 20, 0);
        check(lastUrl == null && "PTR".equals(stockLog), "a key set to Off is untouched");

        lastUrl = null; stockLog = "";
        menu.keyPressed(115, 33, 1); menu.keyTyped(115, 33, 1); menu.keyReleased(115, 33, 1);
        check(lastUrl == null && "PTR".equals(stockLog), "another terminal is untouched");

        set(CarPlaySettingsUi.class, "currentKeyHold", Integer.valueOf(0));
        lastUrl = null; stockLog = "";
        menu.keyPressed(115, 33, 0); menu.keyTyped(115, 33, 0);
        check("home:".equals(lastUrl), "without the hold option the action fires on the press");
        backdate(menu, ConsoleKeyCarPlay.HOLD_MS + 50);
        menu.keyReleased(115, 33, 0);
        check("PR".equals(stockLog), "without the hold option a long press is not stock");

        /* Real hold timer: fires stock action at HOLD_MS before release, and release does not double-fire. */
        set(CarPlayApp.class, "active", Boolean.TRUE);
        set(CarPlaySettingsUi.class, "currentKeyHold", Integer.valueOf(1));
        lastUrl = null; stockLog = "";
        menu.keyPressed(115, 33, 0); menu.keyTyped(115, 33, 0);
        Thread.sleep(ConsoleKeyCarPlay.HOLD_MS + 80L);
        check("PT".equals(stockLog) && lastUrl == null, "held MENU fires stock typed at HOLD_MS before release");
        menu.keyReleased(115, 33, 0);
        check("PTR".equals(stockLog) && lastUrl == null, "release after hold timer does not double-fire");

        testStartingSession(make, stock);

        /* MENU only remaps while CarPlay owns the screen; off-screen it stays stock MMI MENU. */
        final boolean[] onScreen = { false };
        ConsoleKeyCarPlay.setScreenChecker(new ConsoleKeyCarPlay.ScreenChecker() {
            public boolean isCarPlayOnScreen() { return onScreen[0]; }
        });
        lastUrl = null; stockLog = "";
        menu.keyPressed(115, 33, 0); menu.keyTyped(115, 33, 0); menu.keyReleased(115, 33, 0);
        check("PTR".equals(stockLog) && lastUrl == null, "MENU off CarPlay screen stays stock immediately");
        check(ConsoleKeyCarPlay.isKeyActive(NAV, true, false), "source key still switches into CarPlay off-screen");
        onScreen[0] = true;
        lastUrl = null; stockLog = "";
        menu.keyPressed(115, 33, 0); menu.keyTyped(115, 33, 0); menu.keyReleased(115, 33, 0);
        check("PR".equals(stockLog) && "home:".equals(lastUrl), "MENU on CarPlay screen remaps to Home");
        /* openUrl must sample isCarPlayOnScreen() BEFORE invoking urlRequester.open() so a fast
         * synchronous SCREEN=DEVICE hand-over inside open() cannot suppress the MMI HMI switch. */
        final StringBuffer order = new StringBuffer();
        ConsoleKeyCarPlay.setScreenChecker(new ConsoleKeyCarPlay.ScreenChecker() {
            public boolean isCarPlayOnScreen() { order.append("S"); return false; }
        });
        ConsoleKeyCarPlay.setUrlRequester(new ConsoleKeyCarPlay.UrlRequester() {
            public void open(String url) { order.append("U"); lastUrl = url; }
        });
        lastUrl = null;
        check(ConsoleKeyCarPlay.openUrl("app:com.apple.MobileSMS", null), "openUrl returns true");
        check("SU".equals(order.toString()) && "app:com.apple.MobileSMS".equals(lastUrl),
            "openUrl must check screen ownership before urlRequester.open: " + order);

        /* CarPlayDisclaimerSkip.openPhone: single URL+switch per guard->enter pair, unconditional
         * switch even when screenOwned reports true, exit clears for fresh entry, failure does
         * not lock out retry, separate terminals and prior console press do not suppress each other. */
        final int[] choice4095 = { 0 };
        final int[] flips = { 0 };
        final boolean[] failGet = { false };
        final int[] urlCount = { 0 };
        final int[] uiCount = { 0 };
        IFrameworkAccess fakeFw = fakeFramework(choice4095, flips, failGet);

        ConsoleKeyCarPlay.setScreenChecker(new ConsoleKeyCarPlay.ScreenChecker() {
            public boolean isCarPlayOnScreen() { return true; }
        });
        ConsoleKeyCarPlay.setUrlRequester(new ConsoleKeyCarPlay.UrlRequester() {
            public void open(String url) { urlCount[0]++; lastUrl = url; }
        });
        ConsoleKeyCarPlay.setUiRequester(new ConsoleKeyCarPlay.UiRequester() {
            public void open(int ui) { uiCount[0]++; lastUi = ui; }
        });

        /* Prior console-key press sets lastPress, yet openPhone must still send mobilephone: and flip 4095. */
        CarPlayDisclaimerSkip.onPhoneDisclaimerExit(0);
        CarPlayDisclaimerSkip.onPhoneDisclaimerExit(1);
        CarPlayDisclaimerSkip.press(fakeFw, "console key");
        check(flips[0] == 1, "prior press flipped 4095 once");
        lastUrl = null;
        CarPlayDisclaimerSkip.openPhone(fakeFw, 0, "phone transition 300002");
        check("mobilephone:".equals(lastUrl) && urlCount[0] == 1 && flips[0] == 2,
            "openPhone sends mobilephone: and flips 4095 even when on-screen and after prior press");

        /* Immediate execEnterAction on same terminal is deduplicated (0 extra URLs, 0 extra flips). */
        CarPlayDisclaimerSkip.openPhone(fakeFw, 0, "phone enter 300553");
        check(urlCount[0] == 1 && flips[0] == 2, "guard+enter pair must not double-send mobilephone: or 4095");

        /* Independent terminal 1 is not suppressed by terminal 0. */
        CarPlayDisclaimerSkip.openPhone(fakeFw, 1, "phone enter 300553");
        check(urlCount[0] == 2 && flips[0] == 3, "other terminal must not be suppressed");

        /* Exiting state 300553 clears the terminal marker so a fresh entry works immediately. */
        CarPlayDisclaimerSkip.onPhoneDisclaimerExit(0);
        CarPlayDisclaimerSkip.openPhone(fakeFw, 0, "phone enter 300553");
        check(urlCount[0] == 3 && flips[0] == 4, "exit clears per-terminal marker for fresh entry");

        /* Transient HMI model failure on guard: URL succeeded once (must NOT resend on enter),
         * while 4095 flip failed (MUST succeed on enter). */
        CarPlayDisclaimerSkip.onPhoneDisclaimerExit(0);
        urlCount[0] = 0;
        int flipsBefore = flips[0];
        failGet[0] = true;
        CarPlayDisclaimerSkip.openPhone(fakeFw, 0, "phone transition 300002");
        check(urlCount[0] == 1 && flips[0] == flipsBefore, "failed model lookup sent URL once and did not flip 4095");
        failGet[0] = false;
        CarPlayDisclaimerSkip.openPhone(fakeFw, 0, "phone enter 300553");
        check(urlCount[0] == 1 && flips[0] == flipsBefore + 1, "enter completes 4095 flip without duplicating URL");

        /* Null framework on guard, then valid framework on enter: 1 URL, 1 flip. */
        CarPlayDisclaimerSkip.onPhoneDisclaimerExit(0);
        urlCount[0] = 0;
        flipsBefore = flips[0];
        CarPlayDisclaimerSkip.openPhone(null, 0, "phone transition 300002");
        check(urlCount[0] == 1 && flips[0] == flipsBefore, "null framework on guard sends URL only");
        CarPlayDisclaimerSkip.openPhone(fakeFw, 0, "phone enter 300553");
        check(urlCount[0] == 1 && flips[0] == flipsBefore + 1, "valid framework on enter completes 4095 flip once");

        /* Delayed guard -> enter (1500 ms without exit, < 5000 ms abandon timeout) stays deduplicated. */
        CarPlayDisclaimerSkip.onPhoneDisclaimerExit(0);
        urlCount[0] = 0;
        flipsBefore = flips[0];
        CarPlayDisclaimerSkip.openPhone(fakeFw, 0, "phone transition 300002");
        Field startedField = CarPlayDisclaimerSkip.class.getDeclaredField("entryStartedAt");
        startedField.setAccessible(true);
        long[] startedArr = (long[]) startedField.get(null);
        startedArr[0] -= 1500L;
        CarPlayDisclaimerSkip.openPhone(fakeFw, 0, "phone enter 300553");
        check(urlCount[0] == 1 && flips[0] == flipsBefore + 1, "1.5s guard->enter delay without exit must not duplicate");

        /* Exit during in-flight URL call must not be clobbered when old call returns. */
        CarPlayDisclaimerSkip.onPhoneDisclaimerExit(0);
        urlCount[0] = 0;
        flipsBefore = flips[0];
        ConsoleKeyCarPlay.setUrlRequester(new ConsoleKeyCarPlay.UrlRequester() {
            public void open(String url) {
                urlCount[0]++;
                CarPlayDisclaimerSkip.onPhoneDisclaimerExit(0);
            }
        });
        CarPlayDisclaimerSkip.openPhone(fakeFw, 0, "phone transition 300002");
        check(urlCount[0] == 1 && flips[0] == flipsBefore,
            "exit during URL dispatch must abort the stale 4095 flip before running it");
        ConsoleKeyCarPlay.setUrlRequester(new ConsoleKeyCarPlay.UrlRequester() {
            public void open(String url) { urlCount[0]++; lastUrl = url; }
        });
        CarPlayDisclaimerSkip.openPhone(fakeFw, 0, "phone enter 300553");
        check(urlCount[0] == 2 && flips[0] == flipsBefore + 1, "exit during in-flight call must allow subsequent fresh entry");

        /* Overlapping valid entry while null-framework guard is in flight inside URL dispatch:
         * must still flip 4095 immediately without duplicating the URL request. */
        CarPlayDisclaimerSkip.onPhoneDisclaimerExit(0);
        urlCount[0] = 0;
        flipsBefore = flips[0];
        ConsoleKeyCarPlay.setUrlRequester(new ConsoleKeyCarPlay.UrlRequester() {
            public void open(String url) {
                urlCount[0]++;
                CarPlayDisclaimerSkip.openPhone(fakeFw, 0, "overlapping enter 300553");
            }
        });
        CarPlayDisclaimerSkip.openPhone(null, 0, "null guard 300002");
        check(urlCount[0] == 1 && flips[0] == flipsBefore + 1,
            "overlapping valid entry during null-fw guard must complete 4095 flip once (urls=" + urlCount[0] + " flips=" + (flips[0] - flipsBefore) + ")");

        /* Overlapping valid entry while a failing guard is in flight inside choice lookup:
         * failing guard must hand off to the queued valid framework and flip 4095 once. */
        CarPlayDisclaimerSkip.onPhoneDisclaimerExit(0);
        urlCount[0] = 0;
        flipsBefore = flips[0];
        ConsoleKeyCarPlay.setUrlRequester(new ConsoleKeyCarPlay.UrlRequester() {
            public void open(String url) { urlCount[0]++; lastUrl = url; }
        });
        IFrameworkAccess overlappingBadFw = (IFrameworkAccess) Proxy.newProxyInstance(
            IFrameworkAccess.class.getClassLoader(), new Class<?>[]{ IFrameworkAccess.class },
            (p, m, a) -> {
                if ("getHmiServiceApp".equals(m.getName())) {
                    CarPlayDisclaimerSkip.openPhone(fakeFw, 0, "overlapping valid enter");
                    throw new RuntimeException("transient failing guard");
                }
                return null;
            });
        CarPlayDisclaimerSkip.openPhone(overlappingBadFw, 0, "failing guard");
        check(urlCount[0] == 1 && flips[0] == flipsBefore + 1,
            "overlapping valid entry during failing guard must complete 4095 flip once (urls=" + urlCount[0] + " flips=" + (flips[0] - flipsBefore) + ")");

        /* Throwing UrlRequester must still flip 4095 unconditionally. */
        CarPlayDisclaimerSkip.onPhoneDisclaimerExit(0);
        flipsBefore = flips[0];
        ConsoleKeyCarPlay.setUrlRequester(new ConsoleKeyCarPlay.UrlRequester() {
            public void open(String url) { throw new RuntimeException("boom"); }
        });
        CarPlayDisclaimerSkip.openPhone(fakeFw, 0, "phone enter 300553");
        check(flips[0] == flipsBefore + 1, "throwing requester must still flip 4095");

        /* Unbound UrlRequester falls back to UiRequester(UI_PHONE=2) + 4095; fully unbound still flips 4095. */
        CarPlayDisclaimerSkip.onPhoneDisclaimerExit(0);
        ConsoleKeyCarPlay.setUrlRequester(null);
        lastUi = 0;
        flipsBefore = flips[0];
        CarPlayDisclaimerSkip.openPhone(fakeFw, 0, "phone enter 300553");
        check(lastUi == 2 && uiCount[0] == 1 && flips[0] == flipsBefore + 1, "unbound URL requester falls back to UI_PHONE=2 and flips 4095");

        CarPlayDisclaimerSkip.onPhoneDisclaimerExit(0);
        ConsoleKeyCarPlay.setUiRequester(null);
        flipsBefore = flips[0];
        CarPlayDisclaimerSkip.openPhone(fakeFw, 0, "phone enter 300553");
        check(flips[0] == flipsBefore + 1, "fully unbound openPhone still flips 4095");

        /* Null framework in press() must not advance lastPress or suppress a subsequent real press. */
        set(CarPlayDisclaimerSkip.class, "lastPress", Long.valueOf(0L));
        flipsBefore = flips[0];
        CarPlayDisclaimerSkip.press(null, "null test");
        CarPlayDisclaimerSkip.press(fakeFw, "after null");
        check(flips[0] == flipsBefore + 1, "null framework press must not block valid press");

        ConsoleKeyCarPlay.setScreenChecker(null);
        ConsoleKeyCarPlay.setUrlRequester(null);
        ConsoleKeyCarPlay.setUiRequester(null);
        System.out.println("ConsoleKeyCarPlay: actions, defaults, hold decision, button wrapper, hold timer and Phone disclaimer skip");
    }
}
