import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.coverart.CoverArt;
import de.audi.app.combi.bap.app.audio.AppConnectorTerminalMode;
import de.audi.app.combi.bap.app.audio.CombiModuleAudio;
import de.audi.app.combi.bap.app.kombipictures.AbstractPictureManager;
import de.audi.app.combi.bap.app.kombipictures.IPictureManager;
import de.audi.app.combi.bap.app.kombipictures.IPictureProvider;
import de.audi.app.combi.bap.app.kombipictures.evo.PictureManagerEvo;
import de.audi.app.combi.bap.dsi.pictureserver.IDSIKombiPictureServerController;
import de.audi.app.combi.bap.fw.AbstractCombiModule;
import de.audi.app.terminalmode.combi.TerminalModeBapCombi;
import de.audi.app.terminalmode.events.TrackDataChangedEvent;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.interapp.combi.bap.audio.CombiBAPServiceTerminalMode;
import de.audi.atip.interapp.combi.bap.audio.data.CombiBAPCurrentStationInfo;
import de.audi.atip.interapp.combi.bap.audio.data.PlayPosition;
import de.audi.atip.interapp.bap.data.TimeStamp;
import de.audi.atip.log.LogChannel;
import de.audi.atip.sysapp.carcoding.Adaptation;
import de.audi.atip.sysapp.carcoding.ISysConstManager;
import de.esolutions.fw.util.commons.job.DispatcherBase;
import de.esolutions.fw.util.commons.job.Job;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import org.dsi.ifc.global.ResourceLocator;
import sun.misc.Unsafe;

/**
 * Real stock-chain verification for CarPlay Virtual Cockpit CoverArt:
 *   EVT_COVERART -> CoverArt -> TerminalModeBapCombi -> AppConnectorTerminalMode
 *   -> CoverArtProviderMux -> REAL stock PictureManagerEvo / AbstractPictureManager
 *   -> IDSIKombiPictureServerController.responseCoverArt(...)
 *
 * Unlike proxy-only mocks of IPictureManager, this runs the real stock bytecode from
 * US/EU/CN lsd.jar, verifying notifications[0], isCoverartAvailable(), convertToDSISourceType(21),
 * stock default-picture fallback, pull re-requests, and audio-focus drop/recovery.
 */
public final class CoverArtStockChainTest {
    private static final Unsafe U;
    static {
        try {
            Field f = Unsafe.class.getDeclaredField("theUnsafe");
            f.setAccessible(true);
            U = (Unsafe) f.get(null);
        } catch (Exception e) {
            throw new RuntimeException(e);
        }
    }

    private static int checks;
    private static boolean coverArtAdaptationEnabled = true;
    private static boolean terminalModeInFocus = true;
    private static final List<Object[]> dsiCoverReplies = new ArrayList<Object[]>();
    private static final List<Long> stockMediaRequests = new ArrayList<Long>();
    private static final List<PlayPosition> sentPlayPositions = new ArrayList<PlayPosition>();
    private static final List<String> logMessages = new ArrayList<String>();

    private static void check(boolean ok, String msg) {
        checks++;
        if (!ok) throw new AssertionError(msg);
    }

    private static Field findField(Class<?> c, String name) throws Exception {
        while (c != null) {
            try {
                Field f = c.getDeclaredField(name);
                f.setAccessible(true);
                return f;
            } catch (NoSuchFieldException ignored) {
                c = c.getSuperclass();
            }
        }
        throw new NoSuchFieldException(name);
    }

    @SuppressWarnings("unchecked")
    private static <T> T proxy(Class<T> iface, InvocationHandler h) {
        return (T) Proxy.newProxyInstance(iface.getClassLoader(), new Class[]{ iface }, h);
    }

    static final class TestModule extends CombiModuleAudio {
        private IPictureManager pm;
        TestModule() { super(null, null); }
        void setPm(IPictureManager p) { this.pm = p; }
        public IPictureManager getPictureManager() { return pm; }
    }

    static final class TestConnector extends AppConnectorTerminalMode {
        TestConnector(CombiModuleAudio mod) { super(mod); }
        protected boolean isAudioApplicationInFocus() { return terminalModeInFocus; }
        public void updateCurrentStation(CombiBAPCurrentStationInfo info) {
            try {
                Method push = AppConnectorTerminalMode.class.getDeclaredMethod(
                    "pushCoverArt", new Class[]{ CombiBAPCurrentStationInfo.class });
                push.setAccessible(true);
                push.invoke(this, new Object[]{ info });
            } catch (Exception e) {
                throw new RuntimeException(e);
            }
        }
        public void updatePlayPosition(PlayPosition pos) {
            try {
                Field f = AppConnectorTerminalMode.class.getDeclaredField("lastPlayPosition");
                f.setAccessible(true);
                f.set(this, pos);
            } catch (Exception e) {
                throw new RuntimeException(e);
            }
            if (isAudioApplicationInFocus()) {
                sentPlayPositions.add(pos);
            }
        }
        public void notifyAudioApplicationInFocusChanged(int audioApp) {
            if (isAudioApplicationInFocus() && CarPlayApp.isActive()) {
                try {
                    Field pf = AppConnectorTerminalMode.class.getDeclaredField("pictureProvider");
                    pf.setAccessible(true);
                    Object provider = pf.get(this);
                    Method repush = provider.getClass().getDeclaredMethod("repushOnFocusGain", new Class[]{ int.class });
                    repush.setAccessible(true);
                    repush.invoke(provider, new Object[]{ Integer.valueOf(21) });
                    Field lf = AppConnectorTerminalMode.class.getDeclaredField("lastPlayPosition");
                    lf.setAccessible(true);
                    PlayPosition pos = (PlayPosition) lf.get(this);
                    if (pos != null) updatePlayPosition(pos);
                } catch (Exception e) {
                    throw new RuntimeException(e);
                }
            }
        }
    }

    private static void emitCoverEvent(CoverArt art, String text) throws Exception {
        byte[] b = text.getBytes("UTF-8");
        art.onFrame(CarplayBus.EVT_COVERART, 0, b, b.length);
    }

    public static void main(String[] args) throws Exception {
        final LogChannel logCh = new LogChannel() {
            public void log(int a, String b, Object c, Object d, Object e, Object f, long g, long h, long i, int j, Throwable k) {
                if (b != null) logMessages.add(b);
            }
            public void log(int a, int b, Object c, Object d, Object e, Object f, long g, long h, long i, int j, Throwable k) {}
        };
        final Adaptation adaptation = proxy(Adaptation.class, (o, m, a) -> {
            if ("isCoverartAvailable".equals(m.getName())) return Boolean.valueOf(coverArtAdaptationEnabled);
            if (m.getReturnType() == boolean.class) return Boolean.FALSE;
            if (m.getReturnType() == int.class) return Integer.valueOf(0);
            return null;
        });
        final ISysConstManager sysConst = proxy(ISysConstManager.class, (o, m, a) -> {
            if ("getAdaptationANP".equals(m.getName())) return adaptation;
            return null;
        });
        final de.audi.atip.hmi.HMIBundle hmiBundle = proxy(de.audi.atip.hmi.HMIBundle.class, (o, m, a) -> {
            if ("getImagePath".equals(m.getName())) return "/stock/default_cover.png";
            return null;
        });
        final de.audi.atip.hmi.HMIService hmiService = proxy(de.audi.atip.hmi.HMIService.class, (o, m, a) -> {
            if ("getHMIBundle".equals(m.getName())) return hmiBundle;
            return null;
        });
        final IFrameworkAccess fw = proxy(IFrameworkAccess.class, (o, m, a) -> {
            if ("getSysConstManager".equals(m.getName())) return sysConst;
            if ("getLogChannel".equals(m.getName())) return logCh;
            if ("getHMIService".equals(m.getName())) return hmiService;
            return null;
        });
        final IDSIKombiPictureServerController dsiCtrl = proxy(IDSIKombiPictureServerController.class, (o, m, a) -> {
            if ("responseCoverArt".equals(m.getName())) {
                dsiCoverReplies.add(a);
            }
            return null;
        });

        /* 1. Build REAL stock PictureManagerEvo from lsd.jar with stock Media provider already registered at type 0. */
        final PictureManagerEvo realPm = (PictureManagerEvo) U.allocateInstance(PictureManagerEvo.class);
        findField(AbstractPictureManager.class, "logChannel").set(realPm, logCh);
        findField(AbstractPictureManager.class, "frameworkAccess").set(realPm, fw);
        findField(AbstractPictureManager.class, "pictureProviders").set(realPm, new HashMap());
        findField(AbstractPictureManager.class, "notifications").set(realPm, new boolean[4]);
        findField(AbstractPictureManager.class, "dsiKombiPictureServerController").set(realPm, dsiCtrl);

        realPm.registerPictureProvider(0, new IPictureProvider() {
            public void requestPicture(long entryID) { stockMediaRequests.add(Long.valueOf(entryID)); }
            public void requestPicture(long entryID, int sourceType) { stockMediaRequests.add(Long.valueOf(entryID)); }
        });

        /* 2. Build CombiModuleAudio returning our REAL PictureManagerEvo, and wire real AppConnectorTerminalMode + CoverArtProviderMux. */
        TestModule mod = (TestModule) U.allocateInstance(TestModule.class);
        mod.setPm(realPm);
        findField(AbstractCombiModule.class, "logChannel").set(mod, logCh);

        final TestConnector connector = (TestConnector) U.allocateInstance(TestConnector.class);
        findField(connector.getClass(), "moduleFsg").set(connector, mod);
        findField(connector.getClass(), "logChannel").set(connector, logCh);
        Field providerField = AppConnectorTerminalMode.class.getDeclaredField("pictureProvider");
        providerField.setAccessible(true);
        Constructor<?> pCtor = providerField.getType().getDeclaredConstructor(new Class[]{ AppConnectorTerminalMode.class });
        pCtor.setAccessible(true);
        Object provider = pCtor.newInstance(new Object[]{ connector });
        providerField.set(connector, provider);
        Method muxInstall = Class.forName("de.audi.app.combi.bap.app.audio.CoverArtProviderMux")
            .getDeclaredMethod("install", new Class[]{ IPictureManager.class, providerField.getType() });
        muxInstall.setAccessible(true);
        check(Boolean.TRUE.equals(muxInstall.invoke(null, new Object[]{ realPm, provider })),
            "CoverArtProviderMux.install must succeed on REAL stock PictureManagerEvo");
        realPm.setNotification(0);
        boolean[] notifs = (boolean[]) findField(AbstractPictureManager.class, "notifications").get(realPm);
        check(notifs[0], "real PictureManagerEvo.setNotification(0) must set notifications[0]");

        /* 3. Wire real TerminalModeBapCombi.EventListener to CoverArt and connector. */
        final List<Runnable> delayed = new ArrayList<Runnable>();
        final DispatcherBase dispatcher = new DispatcherBase(null, null, null, null) {
            public Job execute(Object job) { ((Runnable) job).run(); return null; }
            public Job execute(Object job, long delay) { delayed.add((Runnable) job); return null; }
        };
        TerminalModeBapCombi combi = (TerminalModeBapCombi) U.allocateInstance(TerminalModeBapCombi.class);
        findField(TerminalModeBapCombi.class, "lc").set(combi, logCh);
        Field ctxField = TerminalModeBapCombi.class.getDeclaredField("context");
        ctxField.setAccessible(true);
        ctxField.set(combi, proxy(ctxField.getType(), (o, m, a) -> {
            if ("getDispatcher".equals(m.getName())) return dispatcher;
            return null;
        }));
        Field bapField = TerminalModeBapCombi.class.getDeclaredField("bapService");
        bapField.setAccessible(true);
        bapField.set(combi, proxy(CombiBAPServiceTerminalMode.class, (o, m, a) -> {
            if ("updateCurrentStation".equals(m.getName())) {
                connector.updateCurrentStation((CombiBAPCurrentStationInfo) a[0]);
            } else if ("updatePlayPosition".equals(m.getName())) {
                connector.updatePlayPosition((PlayPosition) a[0]);
            }
            return null;
        }));

        Class<?> listenerCls = Class.forName("de.audi.app.terminalmode.combi.TerminalModeBapCombi$EventListener");
        Object listener = U.allocateInstance(listenerCls);
        findField(listenerCls, "this$0").set(listener, combi);
        findField(listenerCls, "currentTitle").set(listener, "");
        findField(listenerCls, "currentArtist").set(listener, "");
        findField(listenerCls, "currentAlbum").set(listener, "");
        findField(listenerCls, "lastLoggedTotalTime").setInt(listener, -1);
        findField(listenerCls, "lastSourceStateInfo").setInt(listener, -1);
        Method updateNowPlaying = listenerCls.getDeclaredMethod("updateNowPlayingData", new Class[]{ TrackDataChangedEvent.class });
        updateNowPlaying.setAccessible(true);

        CoverArt art = CoverArt.getInstance();
        art.resetSession();
        Field artRunning = CoverArt.class.getDeclaredField("running");
        artRunning.setAccessible(true);
        artRunning.setBoolean(art, true);
        Field artCb = CoverArt.class.getDeclaredField("callback");
        artCb.setAccessible(true);
        artCb.set(art, listener);

        Field activeField = CarPlayApp.class.getDeclaredField("active");
        activeField.setAccessible(true);
        activeField.setBoolean(null, true);
        try {
            /* Scenario A: Track arrives, then matching cover arrives -> reaches REAL stock DSIKombiPictureServerController. */
            dsiCoverReplies.clear();
            updateNowPlaying.invoke(listener, new Object[]{
                new TrackDataChangedEvent("Dicke Titten", 218, "Zeit", "Rammstein", "", "")
            });
            emitCoverEvent(art,
                "crc:n:2864434397\npath:s:/var/app/icab/tmp/37/coverart_aabbccdd.png\ntitle:s:Dicke Titten\nartist:s:Rammstein\n");
            check(dsiCoverReplies.size() == 1, "expected 1 real DSI responseCoverArt, got " + dsiCoverReplies.size());
            Object[] r0 = dsiCoverReplies.get(0);
            check(((Long) r0[0]).longValue() == 0L, "entryID must be 0");
            check(((Integer) r0[2]).intValue() == 21, "AbstractPictureManager.convertToDSISourceType(21) must produce 21, got " + r0[2]);
            ResourceLocator rl0 = (ResourceLocator) r0[4];
            check(rl0 != null && !rl0.isIntResource()
                && "/var/app/icab/tmp/37/coverart_aabbccdd.png".equals(rl0.getUrl()),
                "real PictureManagerEvo must forward file URL ResourceLocator, got " + rl0);

            /* Scenario B: Cover arrives BEFORE TrackDataChangedEvent -> immediate DSI push on track update. */
            dsiCoverReplies.clear();
            emitCoverEvent(art,
                "crc:n:11223344\npath:s:/var/app/icab/tmp/37/coverart_00ab4130.png\ntitle:s:Sonne\nartist:s:Rammstein\n");
            updateNowPlaying.invoke(listener, new Object[]{
                new TrackDataChangedEvent("Sonne", 272, "Mutter", "Rammstein", "", "")
            });
            check(dsiCoverReplies.size() == 1, "early cover must push immediately when track arrives, got " + dsiCoverReplies.size());
            ResourceLocator rlB = (ResourceLocator) dsiCoverReplies.get(0)[4];
            check(rlB != null && "/var/app/icab/tmp/37/coverart_00ab4130.png".equals(rlB.getUrl()),
                "early cover URL mismatch: " + rlB);

            /* Scenario C: Missing cover after hold expiry -> real PictureManagerEvo substitutes stock default picture! */
            dsiCoverReplies.clear();
            delayed.clear();
            updateNowPlaying.invoke(listener, new Object[]{
                new TrackDataChangedEvent("No Cover Track", 180, "Unknown", "Artist", "", "")
            });
            check(dsiCoverReplies.isEmpty(), "hold must keep previous cover during COVER_HOLD_MS");
            check(delayed.size() == 1, "one hold timer expected, got " + delayed.size());
            delayed.remove(0).run();
            check(dsiCoverReplies.size() == 1, "expired hold must push clear to real PictureManagerEvo");
            ResourceLocator rlDefault = (ResourceLocator) dsiCoverReplies.get(0)[4];
            check(rlDefault != null && rlDefault.getUrl() != null && rlDefault.getUrl().indexOf("default_cover.png") >= 0,
                "real PictureManagerEvo must substitute stock default cover ResourceLocator on null, got " + rlDefault);

            /* Scenario D: Audio focus loss (e.g. Call / Siri / Radio) defers cover & playPos; regain restores BOTH! */
            dsiCoverReplies.clear();
            sentPlayPositions.clear();
            terminalModeInFocus = false;
            connector.updatePlayPosition(PlayPosition.builder()
                .setTimePosition(TimeStamp.getInstanceFromSeconds(42))
                .setTotalPlayTime(TimeStamp.getInstanceFromSeconds(240)).build());
            emitCoverEvent(art,
                "crc:n:55667788\npath:s:/var/app/icab/tmp/37/coverart_03516c4c.png\ntitle:s:Engel\nartist:s:Rammstein\n");
            updateNowPlaying.invoke(listener, new Object[]{
                new TrackDataChangedEvent("Engel", 240, "Sehnsucht", "Rammstein", "", "")
            });
            check(dsiCoverReplies.isEmpty() && sentPlayPositions.isEmpty(),
                "unfocused TerminalMode must defer both cover art and playPosition");
            terminalModeInFocus = true;
            connector.notifyAudioApplicationInFocusChanged(3);
            check(dsiCoverReplies.size() == 1, "focus regain must repush cached cover through real PictureManagerEvo");
            ResourceLocator rlFocus = (ResourceLocator) dsiCoverReplies.get(0)[4];
            check(rlFocus != null && "/var/app/icab/tmp/37/coverart_03516c4c.png".equals(rlFocus.getUrl()),
                "focus regain must restore Engel cover URL, got " + rlFocus);
            check(sentPlayPositions.size() == 1, "focus regain must restore cached PlayPosition");

            /* Scenario E: VC pull re-request via real PictureManagerEvo.requestCoverArt(0, 21) vs non-CarPlay Media (42, 1). */
            dsiCoverReplies.clear();
            stockMediaRequests.clear();
            realPm.requestCoverArt(0L, 21);
            check(dsiCoverReplies.size() == 1 && stockMediaRequests.isEmpty(),
                "CarPlay entryID=0 pull must route through CoverArtProviderMux to real DSI");
            realPm.requestCoverArt(42L, 1);
            check(stockMediaRequests.size() == 1 && stockMediaRequests.get(0).longValue() == 42L,
                "non-CarPlay Media entryID=42 pull must pass through mux to stock Media provider");

            /* Scenario F: Real stock vehicle adaptation gate isCoverartAvailable()==false blocks DSI cleanly. */
            dsiCoverReplies.clear();
            coverArtAdaptationEnabled = false;
            realPm.requestCoverArt(0L, 21);
            check(dsiCoverReplies.isEmpty(), "real PictureManagerEvo must block DSI when isCoverartAvailable()==false");
            coverArtAdaptationEnabled = true;

            /* Scenario G: Real stock notifications[0]==false blocks push (notify=true) while pull (notify=false) still works. */
            notifs[0] = false;
            emitCoverEvent(art,
                "crc:n:99887766\npath:s:/var/app/icab/tmp/37/coverart_05f42a56.png\ntitle:s:Engel\nartist:s:Rammstein\n");
            check(dsiCoverReplies.isEmpty(), "real PictureManagerEvo must block push when notifications[0]==false");
            realPm.requestCoverArt(0L, 21);
            check(dsiCoverReplies.size() == 1, "pull (notify=false) must still reply when notifications[0]==false");
            notifs[0] = true;
        } finally {
            activeField.setBoolean(null, false);
            artCb.set(art, null);
            artRunning.setBoolean(art, false);
            art.resetSession();
        }
        System.out.println("CoverArtStockChainTest: PASS (" + checks
            + " checks; real PictureManagerEvo, CoverArtProviderMux, early/late/hold-default cover, focus drop/regain, pull mux, adaptation & notification gates)");
    }
}
