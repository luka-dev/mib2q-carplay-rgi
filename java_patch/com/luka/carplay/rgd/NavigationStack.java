package com.luka.carplay.rgd;

import java.util.Locale;

/** Source selection is separate from compensation. Everything unrecognised,
 * including Apple/Google, uses the unchanged default mapper. Names are
 * display-name aliases from the inspected IPAs, not authenticated bundle IDs. */
final class NavigationStack {
    static final NavigationStack DEFAULT = new NavigationStack("default", new ManeuverCompensation[0]);
    private static final ManeuverCompensation ROUNDABOUT_JUNCTION = new RoundaboutJunctionCompensation();
    static final NavigationStack BAIDU = new NavigationStack("baidu", new ManeuverCompensation[] {
        ROUNDABOUT_JUNCTION, new BaiduRoundaboutCompensation()
    });
    static final NavigationStack AMAP = new NavigationStack("amap", new ManeuverCompensation[] {
        new AmapRoundaboutCompensation()
    });
    static final NavigationStack YANDEX = new NavigationStack("yandex", new ManeuverCompensation[] {
        ROUNDABOUT_JUNCTION, new YandexRoundaboutCompensation()
    });

    final String name;
    private final ManeuverCompensation[] modules;

    private NavigationStack(String name, ManeuverCompensation[] modules) {
        this.name = name;
        this.modules = modules;
    }

    static NavigationStack forSource(String source) {
        String key = sourceKey(source);
        if ("百度地图".equals(key)) return BAIDU;
        if ("amap".equals(key) || "高德地图".equals(key) || "高德地圖".equals(key)
                || "amapiphone".equals(key)) return AMAP;
        if ("yandex navi".equals(key) || "yandex navigator".equals(key)
                || "yandexnavimaps".equals(key) || "навигатор".equals(key)
                || "навігатор".equals(key) || "yandex maps".equals(key)
                || "yandexmaps".equals(key) || "яндекс карты".equals(key)
                || "яндекс карти".equals(key)) return YANDEX;
        return DEFAULT;
    }

    private static final int PROV_OTHER = 0;
    private static final int PROV_BAIDU = 1;
    private static final int PROV_AMAP = 2;
    private static final int PROV_YANDEX = 3;
    private static final int PROV_GOOGLE = 4;
    private static final int PROV_WAZE = 5;
    private static final int PROV_TWOGIS = 6;
    private static final int PROV_TOMTOM = 7;
    private static final int PROV_SYGIC = 8;
    private static final int PROV_HERE = 9;
    private static final int PROV_OSMAND = 10;
    private static final int PROV_MAPY_COM = 11;
    private static final int PROV_PETAL = 12;
    private static final int PROV_MAGIC_EARTH = 13;
    private static final int PROV_ORGANIC_MAPS = 14;
    private static final int PROV_COMAPS = 15;
    private static final int PROV_COYOTE = 16;
    private static final int PROV_FLITSMEISTER = 17;
    private static final int PROV_BLITZER = 18;
    private static final int PROV_GARMIN = 19;
    private static final int PROV_NAVIGON = 20;
    private static final int PROV_KAKAO = 21;
    private static final int PROV_NAVER = 22;
    private static final int PROV_TMAP = 23;
    private static final int PROV_YAHOO = 24;
    private static final int PROV_TENCENT = 25;

    /** Locale-independent matching; localized Yandex names contain U+00A0 and
     * the native bus sanitises bytes < 0x20 to spaces. Do not use substring
     * guesses such as "map", "nav" or a maneuver signature. */
    static String sourceKey(String source) {
        if (source == null) return "";
        int n = source.length();
        char[] buf = new char[n];
        for (int i = 0; i < n; i++) {
            char c = source.charAt(i);
            buf[i] = (c == '\u00a0' || c < ' ') ? ' ' : c;
        }
        return new String(buf).trim().toLowerCase(Locale.ENGLISH);
    }

    private static int providerForKey(String key) {
        if (key.length() == 0) return PROV_OTHER;
        NavigationStack stack = forSource(key);
        if (stack == BAIDU) return PROV_BAIDU;
        if (stack == AMAP) return PROV_AMAP;
        if (stack == YANDEX) return PROV_YANDEX;
        if (key.startsWith("google")) return PROV_GOOGLE;
        if ("waze".equals(key) || key.startsWith("waze ")) return PROV_WAZE;
        if ("2gis".equals(key) || key.startsWith("2gis ")
                || "2\u0433\u0438\u0441".equals(key) || key.startsWith("2\u0433\u0438\u0441 "))
            return PROV_TWOGIS;
        if ("tomtom".equals(key) || key.startsWith("tomtom ")
                || "amigo".equals(key) || key.startsWith("amigo "))
            return PROV_TOMTOM;
        if ("sygic".equals(key) || key.startsWith("sygic ")) return PROV_SYGIC;
        if ("here".equals(key) || key.startsWith("here ")) return PROV_HERE;
        if ("osmand".equals(key) || key.startsWith("osmand ")) return PROV_OSMAND;
        if ("mapy.cz".equals(key) || "mapy.com".equals(key)) return PROV_MAPY_COM;
        if ("petal".equals(key) || key.startsWith("petal ")) return PROV_PETAL;
        if ("magic earth".equals(key)) return PROV_MAGIC_EARTH;
        if ("organic maps".equals(key)) return PROV_ORGANIC_MAPS;
        if ("comaps".equals(key)) return PROV_COMAPS;
        if ("coyote".equals(key) || key.startsWith("coyote ")) return PROV_COYOTE;
        if ("flitsmeister".equals(key)) return PROV_FLITSMEISTER;
        if (key.startsWith("blitzer")) return PROV_BLITZER;
        if ("garmin".equals(key) || key.startsWith("garmin ")) return PROV_GARMIN;
        if ("navigon".equals(key) || key.startsWith("navigon ")) return PROV_NAVIGON;
        if (key.startsWith("kakao") || key.startsWith("\uce74\uce74\uc624")) return PROV_KAKAO;
        if (key.startsWith("naver") || key.startsWith("\ub124\uc774\ubc84")) return PROV_NAVER;
        if ("tmap".equals(key) || "t map".equals(key)) return PROV_TMAP;
        if ("yahoo".equals(key) || key.startsWith("yahoo ") || key.startsWith("yahoo!"))
            return PROV_YAHOO;
        if ("\u817e\u8baf\u5730\u56fe".equals(key) || "\u9a30\u8a0a\u5730\u5716".equals(key))
            return PROV_TENCENT;
        return PROV_OTHER;
    }

    private static final int ROUTE_STATE_NO_ROUTE_SET = 0;
    private static final int ROUTE_STATE_ROUTE_SET = 1;
    private static final int ROUTE_STATE_LOADING = 3;
    private static final int ROUTE_STATE_REROUTING = 5;
    private static final int ROUTE_STATE_PROCEED_TO_ROUTE = 6;

    private static boolean isLoadingToAppleTransition(String prevKey, String nextKey,
                                                      int prevState, int nextState,
                                                      boolean loadingSourceExplicit) {
        return loadingSourceExplicit
            && prevState == ROUTE_STATE_LOADING
            && "apple maps".equals(nextKey)
            && (nextState == ROUTE_STATE_PROCEED_TO_ROUTE
                || nextState == ROUTE_STATE_ROUTE_SET
                || nextState == ROUTE_STATE_REROUTING)
            && prevKey.length() > 0
            && !"apple maps".equals(prevKey)
            && providerForKey(prevKey) == PROV_OTHER;
    }

    /** Returns the normalized localized Apple Maps alias confirmed by a
     * named LOADING -> active "Apple Maps" transition, or null otherwise. */
    static String confirmedAppleAlias(String prev, String next, int prevState, int nextState,
                                      boolean loadingSourceExplicit) {
        String prevKey = sourceKey(prev);
        String nextKey = sourceKey(next);
        if (isLoadingToAppleTransition(prevKey, nextKey, prevState, nextState,
                loadingSourceExplicit)) {
            return prevKey;
        }
        return null;
    }

    /** True when changing from prev to next crosses a real provider boundary
     * (mirrors rgd_is_source_boundary in rgd_hook.c). Unlisted OTHER names may
     * flip to/from literal "apple maps" only on Apple's observed lifecycle edges
     * (named LOADING -> active "apple maps", active "apple maps" -> NO_ROUTE_SET,
     * or a localized alias already confirmed in this route). Active 1 -> 1 switches
     * and unnamed LOADING frames never confirm an alias. */
    static boolean isSourceBoundary(String prev, String next,
                                    int prevState, int nextState,
                                    boolean loadingSourceExplicit,
                                    String knownAppleAlias) {
        String prevKey = sourceKey(prev);
        if (prevKey.length() == 0) return false;
        String nextKey = sourceKey(next);
        if (nextKey.length() == 0) return true;
        int pp = providerForKey(prevKey);
        int np = providerForKey(nextKey);
        if (pp != np) return true;
        if (pp != PROV_OTHER) return false;
        if (prevKey.equals(nextKey)) return false;
        boolean prevIsApple = "apple maps".equals(prevKey);
        boolean nextIsApple = "apple maps".equals(nextKey);
        if (prevIsApple || nextIsApple) {
            String otherKey = prevIsApple ? nextKey : prevKey;
            boolean known = knownAppleAlias != null && knownAppleAlias.length() > 0
                && otherKey.equals(knownAppleAlias);
            boolean loadingToApple = isLoadingToAppleTransition(
                prevKey, nextKey, prevState, nextState, loadingSourceExplicit);
            boolean appleToZero = prevIsApple && nextState == ROUTE_STATE_NO_ROUTE_SET;
            if (known || loadingToApple || appleToZero) return false;
        }
        return true;
    }

    ManeuverSemantics resolve(int type, int junction, int side, int angle, boolean present) {
        return resolve(type, junction, side, ManeuverMapper.DRIVING_SIDE_RIGHT, angle, present);
    }

    ManeuverSemantics resolve(int type, int junction, int side, int fallbackSide,
                              int angle, boolean present) {
        ManeuverSemantics value = new ManeuverSemantics(
            type, junction, side, fallbackSide, angle, present);
        for (int i = 0; i < modules.length; i++) modules[i].apply(value);
        return value;
    }
}
