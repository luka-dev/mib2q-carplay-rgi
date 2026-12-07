import com.luka.carplay.input.ConsoleKeyCarPlay;

/* Console keys: MEDIA sends "media:" (rewritten by media_nav_hook to active player URL),
 * RADIO sends "nowplaying:", NAV sends "maps:", TEL sends "mobilephone:" — never "music:" / UI_MEDIA 4. */
public final class ConsoleKeyCarPlayTest {
    private static final int NAV = 116, MEDIA = 114, TEL = 118, RADIO = 119;
    private static String lastUrl;
    private static int lastUi;

    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    public static void main(String[] args) {
        check("maps:".equals(ConsoleKeyCarPlay.urlFor(NAV)), "NAV url");
        check("media:".equals(ConsoleKeyCarPlay.urlFor(MEDIA)), "MEDIA url");
        check("mobilephone:".equals(ConsoleKeyCarPlay.urlFor(TEL)), "TEL url");
        check("nowplaying:".equals(ConsoleKeyCarPlay.urlFor(RADIO)), "RADIO url");
        check(ConsoleKeyCarPlay.uiFor(NAV) == 3 && ConsoleKeyCarPlay.uiFor(MEDIA) == 5
                && ConsoleKeyCarPlay.uiFor(TEL) == 2 && ConsoleKeyCarPlay.uiFor(RADIO) == 5, "ui ids");
        int[] keys = { NAV, MEDIA, TEL, RADIO };
        for (int i = 0; i < keys.length; i++) {
            check(!"music:".equals(ConsoleKeyCarPlay.urlFor(keys[i])), "music: url on " + keys[i]);
            check(ConsoleKeyCarPlay.uiFor(keys[i]) != 4, "UI_MEDIA on " + keys[i]);
        }
        check(ConsoleKeyCarPlay.urlFor(115) == null && ConsoleKeyCarPlay.uiFor(115) == 0, "unknown key");

        ConsoleKeyCarPlay.setUiRequester(null);
        ConsoleKeyCarPlay.setUrlRequester(null);
        check(!ConsoleKeyCarPlay.requestScreen(MEDIA), "no requester");

        ConsoleKeyCarPlay.setUiRequester(new ConsoleKeyCarPlay.UiRequester() {
            public void open(int ui) { lastUi = ui; }
        });
        check(ConsoleKeyCarPlay.requestScreen(MEDIA) && lastUi == 5 && lastUrl == null, "UI id fallback");
        check(!ConsoleKeyCarPlay.requestScreen(115), "unknown key is not sent");

        ConsoleKeyCarPlay.setUrlRequester(new ConsoleKeyCarPlay.UrlRequester() {
            public void open(String url) { lastUrl = url; }
        });
        lastUi = 0;
        check(ConsoleKeyCarPlay.requestScreen(MEDIA) && "media:".equals(lastUrl) && lastUi == 0,
                "MEDIA sends media: sentinel");
        check(ConsoleKeyCarPlay.requestScreen(RADIO) && "nowplaying:".equals(lastUrl) && lastUi == 0,
                "RADIO sends nowplaying:");

        /* "RADIO Key Opens Radio" takes only RADIO back; the master switch still rules. */
        for (int i = 0; i < keys.length; i++) {
            check(ConsoleKeyCarPlay.diverts(keys[i], true, false), "default diverts " + keys[i]);
            check(!ConsoleKeyCarPlay.diverts(keys[i], false, false)
                    && !ConsoleKeyCarPlay.diverts(keys[i], false, true), "console keys off diverts " + keys[i]);
            check(ConsoleKeyCarPlay.diverts(keys[i], true, true) == (keys[i] != RADIO),
                    "radio-key option changed " + keys[i]);
        }
        check(!ConsoleKeyCarPlay.diverts(115, true, false), "unknown key diverted");
        /* With RADIO back on the radio, MEDIA takes over Now Playing; the rest keep their screens. */
        check("nowplaying:".equals(ConsoleKeyCarPlay.urlFor(MEDIA, true))
                && "media:".equals(ConsoleKeyCarPlay.urlFor(MEDIA, false)), "MEDIA url under the option");
        check("maps:".equals(ConsoleKeyCarPlay.urlFor(NAV, true))
                && "mobilephone:".equals(ConsoleKeyCarPlay.urlFor(TEL, true)), "NAV/TEL url under the option");
        ConsoleKeyCarPlay.setUrlRequester(new ConsoleKeyCarPlay.UrlRequester() {
            public void open(String url) { lastUrl = url; }
        });
        check(ConsoleKeyCarPlay.requestScreen(MEDIA, true) && "nowplaying:".equals(lastUrl),
                "MEDIA must send nowplaying: under the option");
        check(ConsoleKeyCarPlay.requestScreen(MEDIA, false) && "media:".equals(lastUrl),
                "MEDIA must send media: without the option");
        ConsoleKeyCarPlay.setUrlRequester(null);

        ConsoleKeyCarPlay.setUrlRequester(null);
        ConsoleKeyCarPlay.setUiRequester(null);
        System.out.println("ConsoleKeyCarPlay: key URLs, UI ids, requester choice and RADIO key option PASS");
    }
}
