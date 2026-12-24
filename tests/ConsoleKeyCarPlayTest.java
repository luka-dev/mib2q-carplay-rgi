import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.input.ConsoleKeyCarPlay;
import com.luka.carplay.telephony.CarPlayDisclaimerSkip;
import de.audi.atip.hmi.model.ButtonListener;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;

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
        /* CarPlayDisclaimerSkip.openPhone opens mobilephone: via UrlRequester (and falls back cleanly when unbound). */
        lastUrl = null;
        CarPlayDisclaimerSkip.openPhone(null, "phone transition 300002");
        check("mobilephone:".equals(lastUrl), "openPhone sends mobilephone: via UrlRequester");
        ConsoleKeyCarPlay.setScreenChecker(null);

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
        ConsoleKeyCarPlay.setScreenChecker(null);

        ConsoleKeyCarPlay.setUrlRequester(null);
        ConsoleKeyCarPlay.setUiRequester(null);
        CarPlayDisclaimerSkip.openPhone(null, "phone transition 300002");
        System.out.println("ConsoleKeyCarPlay: actions, defaults, hold decision, button wrapper and hold timer");
    }
}
