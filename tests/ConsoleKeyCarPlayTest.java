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

        ConsoleKeyCarPlay.setUrlRequester(null);
        ConsoleKeyCarPlay.setUiRequester(null);
        System.out.println("ConsoleKeyCarPlay: key URLs, UI ids and requester choice PASS");
    }
}
