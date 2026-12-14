import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.List;
import sun.misc.Unsafe;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.coverart.CoverArt;
import de.audi.atip.interapp.combi.bap.audio.CombiBAPServiceTerminalMode;
import de.audi.atip.interapp.combi.bap.audio.data.CombiBAPAudioSource;
import de.audi.atip.interapp.combi.bap.audio.data.CombiBAPCurrentStationInfo;
import de.audi.atip.log.LogChannel;
import de.esolutions.fw.util.commons.job.DispatcherBase;
import de.esolutions.fw.util.commons.job.Job;
import de.audi.app.terminalmode.IContext;
import de.audi.app.terminalmode.ITerminalLogger;
import de.audi.app.terminalmode.SmartphoneManager;
import de.audi.app.terminalmode.audio.IAudioManager;
import de.audi.app.terminalmode.combi.TerminalModeBapCombi;
import de.audi.app.terminalmode.device.IDeviceManager;
import de.audi.app.terminalmode.device.TMDevice;
import de.audi.app.terminalmode.device.TMDeviceID;
import de.audi.app.terminalmode.dsi.IDSIResource;
import de.audi.app.terminalmode.dsi.carplay.CarplayDSILifecycleController.DSICarplayListenerImpl;
import de.audi.app.terminalmode.dsi.carplay.ICarplayDSIControllerListener;
import de.audi.app.terminalmode.events.IEventBus;
import de.audi.app.terminalmode.events.PlaybackInfoChangedEvent;
import de.audi.app.terminalmode.events.TrackDataChangedEvent;
import de.audi.app.terminalmode.events.TrackPlayPositionEvent;
import de.audi.app.terminalmode.statemachine.IStateHandler;
import de.audi.app.terminalmode.statemachine.commands.ReleaseAudioFocus;
import de.audi.atip.utils.reactive.properties.ReadOnlyProperty;
import de.audi.tghu.command.CommandList;
import de.audi.tghu.command.CommandListManager;
import org.dsi.ifc.carplay.TrackData;
import de.audi.app.combi.bap.AbstractCombiConnector;
import de.audi.app.combi.bap.app.audio.AppConnectorTerminalMode;
import de.audi.app.combi.bap.app.audio.CombiModuleAudio;
import de.audi.app.combi.bap.app.kombipictures.IPictureManager;
import de.audi.app.combi.bap.app.kombipictures.IPictureProvider;
import org.dsi.ifc.global.ResourceLocator;

/**
 * Verifies metadata and explicit artwork clears reach MMI and Virtual Cockpit,
 * independently of the 1500 ms audio teardown guard used for YouTube Music skips.
 */
public final class NowPlayingClearTest {
    static final Unsafe U;
    static {
        try {
            Field f = Unsafe.class.getDeclaredField("theUnsafe");
            f.setAccessible(true);
            U = (Unsafe)f.get(null);
        } catch (Exception e) { throw new AssertionError(e); }
    }
    static final LogChannel LOG = new LogChannel() {
        public void log(int a,String b,Object c,Object d,Object e,Object f,long g,long h,long i,int j,Throwable k) { }
        public void log(int a,int b,Object c,Object d,Object e,Object f,long g,long h,long i,int j,Throwable k) { }
    };

    static void setCarPlayActive(boolean active) throws Exception {
        Field f = CarPlayApp.class.getDeclaredField("active");
        f.setAccessible(true);
        f.setBoolean(null, active);
    }

    static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
    }

    static void artwork(String title, int id) throws Exception {
        String data = id == 0 ? "crc:n:0\nclear:n:1\n" :
            "crc:n:" + id + "\npath:s:/tmp/cover.jpg\ntitle:s:" + title + "\nartist:s:Artist B\n";
        byte[] bytes = data.getBytes("UTF-8");
        CoverArt.getInstance().onFrame(CarplayBus.EVT_COVERART, 0, bytes, bytes.length);
    }

    /* Hook event with a CRC-named path, as the native writer publishes it. */
    static void artworkAt(String title, int id, boolean provisional) throws Exception {
        String data = "crc:n:" + id + "\npath:s:/tmp/coverart_" + id + ".png\ntitle:s:" + title
            + "\nartist:s:Artist B\n" + (provisional ? "provisional:n:1\n" : "");
        byte[] bytes = data.getBytes("UTF-8");
        CoverArt.getInstance().onFrame(CarplayBus.EVT_COVERART, 0, bytes, bytes.length);
    }

    static final class TestConnector extends AppConnectorTerminalMode {
        boolean focused;
        TestConnector() { super(null); }
        protected boolean isAudioApplicationInFocus() { return focused; }
    }

    static final class TestAudioModule extends CombiModuleAudio {
        IPictureManager manager;
        TestAudioModule() { super(null, null); }
        public IPictureManager getPictureManager() { return manager; }
    }

    /* Run the shipping connector, mux and provider. Capture the last boundary
     * before the stock picture manager converts a null resource to its default. */
    static void checkClusterPictures(List<CombiBAPCurrentStationInfo> stations) throws Exception {
        TestConnector connector = (TestConnector)U.allocateInstance(TestConnector.class);
        connector.focused = true;
        TestAudioModule module = (TestAudioModule)U.allocateInstance(TestAudioModule.class);
        List<Object[]> replies = new ArrayList<Object[]>();
        module.manager = (IPictureManager)Proxy.newProxyInstance(IPictureManager.class.getClassLoader(),
            new Class[]{IPictureManager.class}, (p, m, a) -> {
                if ("responseCoverArt".equals(m.getName())) replies.add(a);
                return null;
            });
        Field moduleField = AbstractCombiConnector.class.getDeclaredField("moduleFsg");
        moduleField.setAccessible(true);
        moduleField.set(connector, module);
        Field providerField = AppConnectorTerminalMode.class.getDeclaredField("pictureProvider");
        providerField.setAccessible(true);
        Constructor<?> ctor = providerField.getType().getDeclaredConstructor(AppConnectorTerminalMode.class);
        ctor.setAccessible(true);
        Object provider = ctor.newInstance(connector);
        providerField.set(connector, provider);
        List<Long> forwarded = new ArrayList<Long>();
        IPictureProvider stock = (IPictureProvider)Proxy.newProxyInstance(IPictureProvider.class.getClassLoader(),
            new Class[]{IPictureProvider.class}, (p, m, a) -> { forwarded.add((Long)a[0]); return null; });
        Constructor<?> muxCtor = Class.forName("de.audi.app.combi.bap.app.audio.CoverArtProviderMux")
            .getDeclaredConstructor(IPictureProvider.class, providerField.getType());
        muxCtor.setAccessible(true);
        IPictureProvider mux = (IPictureProvider)muxCtor.newInstance(stock, provider);
        Method push = AppConnectorTerminalMode.class.getDeclaredMethod("pushCoverArt", CombiBAPCurrentStationInfo.class);
        push.setAccessible(true);
        push.invoke(connector, stations.get(3));
        mux.requestPicture(0, 21);
        push.invoke(connector, stations.get(4));
        push.invoke(connector, stations.get(4));
        mux.requestPicture(0, 21);
        check(replies.size() == 4 && forwarded.isEmpty(), "duplicate default push or wrong provider");
        for (int i = 0; i < replies.size(); i++) {
            Object[] reply = replies.get(i);
            check(reply[0].equals(0L) && reply[1].equals(21) && reply[3].equals(i % 2 == 0),
                "wrong picture entry, source or push flag");
            ResourceLocator resource = (ResourceLocator)reply[2];
            check(i < 2 ? resource != null && stations.get(3).getPictureURL().equals(resource.getUrl()) :
                resource == null, "cluster re-request retained stale artwork");
        }
        push.invoke(connector, stations.get(5));
        mux.requestPicture(0);
        check(replies.size() == 6 && replies.get(5)[2] != null, "matching artwork after clear unavailable");
        int beforeNonCarPlay = replies.size();
        mux.requestPicture(0, 1);
        check(replies.size() == beforeNonCarPlay && forwarded.size() == 1 && forwarded.get(0) == 0L,
            "non-CarPlay sourceType requesting entryID=0 must forward to stockMedia");
        mux.requestPicture(0, 37);
        mux.requestPicture(0, -1);
        check(replies.size() == beforeNonCarPlay + 2 && forwarded.size() == 1,
            "CarPlay sourceTypes 37 and -1 must be handled by CarPlay provider");
        connector.focused = false;
        mux.requestPicture(0);
        /* Artwork pushed while TerminalMode lacks audio focus is cached, then pushed
         * immediately when TerminalMode gains BAP audio focus. */
        int beforeUnfocused = replies.size();
        push.invoke(connector, stations.get(5));
        check(replies.size() == beforeUnfocused, "unfocused push must defer responseCoverArt");
        connector.focused = true;
        Method repush = providerField.getType().getDeclaredMethod("repushOnFocusGain", int.class);
        repush.setAccessible(true);
        check(Boolean.TRUE.equals(repush.invoke(provider, Integer.valueOf(21))),
            "focus gain must repush cached cover art");
        check(replies.size() == beforeUnfocused + 1 && replies.get(beforeUnfocused)[2] != null
                && Boolean.TRUE.equals(replies.get(beforeUnfocused)[3]),
            "focus gain must push cached cover art with push=true");
        /* Duplicate push of the identical picture while focused (e.g. live lyric text
         * updates) must skip redundant MOST/BAP image transfer, while explicit VC
         * requestPicture() still responds. */
        int beforeDupPush = replies.size();
        push.invoke(connector, stations.get(5));
        check(replies.size() == beforeDupPush, "duplicate identical artwork push must be deduplicated");
        mux.requestPicture(0, 21);
        check(replies.size() == beforeDupPush + 1 && replies.get(beforeDupPush)[2] != null
                && Boolean.FALSE.equals(replies.get(beforeDupPush)[3]),
            "cluster re-request after dedup must still respond");
        /* Focus loss followed by direct update() on focus regain must push again. */
        connector.focused = false;
        push.invoke(connector, stations.get(5));
        connector.focused = true;
        int beforeFocusUpdate = replies.size();
        push.invoke(connector, stations.get(5));
        check(replies.size() == beforeFocusUpdate + 1 && replies.get(beforeFocusUpdate)[2] != null
                && Boolean.TRUE.equals(replies.get(beforeFocusUpdate)[3]),
            "update after focus loss/regain must push artwork again");
        mux.requestPicture(42, 21);
        check(forwarded.size() == 3 && forwarded.get(0) == 0 && forwarded.get(1) == 0 && forwarded.get(2) == 42,
            "non-CarPlay requests must use the stock provider");
    }

    public static void main(String[] args) throws Exception {
        /* 1. DSICarplayListenerImpl stays stock: events pass immediately and duplicate
         *    (0, 0) play positions on upcomingPlayback -> clearNowPlayingInfo are
         *    deduplicated so MMI's ModelGroup is never flushed during the empty state. */
        final List<TrackDataChangedEvent> busTracks = new ArrayList<TrackDataChangedEvent>();
        final List<TrackPlayPositionEvent> busPositions = new ArrayList<TrackPlayPositionEvent>();
        DispatcherBase dummyDispatcher = (DispatcherBase)U.allocateInstance(DispatcherBase.class);
        IEventBus bus = (IEventBus)Proxy.newProxyInstance(
            IEventBus.class.getClassLoader(), new Class[]{IEventBus.class}, (p, m, a) -> {
                if ("updateNowPlayingData".equals(m.getName())) busTracks.add((TrackDataChangedEvent)a[0]);
                if ("updatePlayPosition".equals(m.getName())) busPositions.add((TrackPlayPositionEvent)a[0]);
                return m.getReturnType() == boolean.class ? Boolean.TRUE : null;
            });
        DSICarplayListenerImpl dsiListener = new DSICarplayListenerImpl(LOG, dummyDispatcher, bus, null);
        dsiListener.updateNowPlayingData(new TrackData("Song B", 0, "Album B", "Artist B", "", ""), 1);
        dsiListener.updateNowPlayingData(new TrackData("", 0, "", "", "", ""), 1);
        dsiListener.updateNowPlayingData(new TrackData("Song B", 215000, "Album B", "Artist B", "", ""), 1);
        check(busTracks.size() == 3, "DSICarplayListenerImpl must remain stock pass-through");
        check(busPositions.size() == 2,
            "notifyPlayPosition must deduplicate (0,0) across upcomingPlayback -> clearNowPlayingInfo");
        check(busPositions.get(0).getTotalTimeOfTrack() == 0 && busPositions.get(1).getTotalTimeOfTrack() == 215,
            "unexpected play position sequence");

        /* 2. Metadata clears must reach VC, including while CarPlay remains active. */
        final List<CombiBAPCurrentStationInfo> stations = new ArrayList<CombiBAPCurrentStationInfo>();
        TerminalModeBapCombi combi = (TerminalModeBapCombi)U.allocateInstance(TerminalModeBapCombi.class);
        Field lcField = TerminalModeBapCombi.class.getDeclaredField("lc");
        lcField.setAccessible(true);
        lcField.set(combi, LOG);
        CombiBAPServiceTerminalMode bapProxy = (CombiBAPServiceTerminalMode)Proxy.newProxyInstance(
            CombiBAPServiceTerminalMode.class.getClassLoader(),
            new Class[]{CombiBAPServiceTerminalMode.class},
            (p, m, a) -> {
                if ("updateCurrentStation".equals(m.getName())) {
                    stations.add((CombiBAPCurrentStationInfo)a[0]);
                }
                return null;
            });
        Field bapField = TerminalModeBapCombi.class.getDeclaredField("bapService");
        bapField.setAccessible(true);
        bapField.set(combi, bapProxy);

        Class<?> evClass = Class.forName("de.audi.app.terminalmode.combi.TerminalModeBapCombi$EventListener");
        Constructor<?> evCtor = evClass.getDeclaredConstructors()[0];
        evCtor.setAccessible(true);
        Object[] ctorArgs = new Object[evCtor.getParameterTypes().length];
        for (int i = 0; i < ctorArgs.length; i++) {
            if (evCtor.getParameterTypes()[i] == TerminalModeBapCombi.class) ctorArgs[i] = combi;
        }
        Object evListener = evCtor.newInstance(ctorArgs);
        Method updateTrack = evClass.getDeclaredMethod("updateNowPlayingData", new Class[]{TrackDataChangedEvent.class});
        updateTrack.setAccessible(true);
        Field running = CoverArt.class.getDeclaredField("running");
        running.setAccessible(true);
        running.setBoolean(CoverArt.getInstance(), true);
        Method applyCoverArt = evClass.getDeclaredMethod("refreshArtwork");
        applyCoverArt.setAccessible(true);
        Method resetCoverMerge = evClass.getDeclaredMethod("resetCoverMerge", new Class[0]);
        resetCoverMerge.setAccessible(true);
        Field currentTitleField = evClass.getDeclaredField("currentTitle");
        currentTitleField.setAccessible(true);

        setCarPlayActive(true);
        try {
            for (int i = 0; i < busTracks.size(); i++) {
                updateTrack.invoke(evListener, new Object[]{busTracks.get(i)});
                if (i == 1) {
                    check("".equals(currentTitleField.get(evListener)), "metadata clear retained stale title");
                    /* Late artwork must not resurrect a cleared title. */
                    artwork("Song A", 6);
                    applyCoverArt.invoke(evListener);
                    check(stations.size() == 2, "late artwork resurrected cleared metadata");
                }
            }
            check(stations.size() == 3,
                "VC must receive all three metadata updates, including the empty clear");
            check("".equals(stations.get(1).getPrimaryInformation())
                    && stations.get(1).getPrimaryInformationType() == 0,
                "empty metadata did not reach BAP");

            artwork("Song B", 7);
            applyCoverArt.invoke(evListener);
            check(stations.get(3).getPictureID() == 8, "late artwork was not attached");
            artwork("Song B", 0);
            applyCoverArt.invoke(evListener);
            check(stations.size() == 5
                    && stations.get(4).getPictureID() == new CombiBAPCurrentStationInfo().getPictureID()
                    && stations.get(4).getPictureURL() == null
                    && "Song B".equals(stations.get(4).getPrimaryInformation()),
                "explicit artwork clear must remove the picture and preserve track text");
            artwork("Song B", 7);
            applyCoverArt.invoke(evListener);
            check(stations.size() == 6 && stations.get(5).getPictureID() == 8,
                "same artwork after clear must force a VC refresh");
            checkClusterPictures(stations);

            /* Cache receives events even without audio focus. Reacquiring focus must
             * replay the clear, not the preceding song; a session reset replays nothing. */
            Field evField = TerminalModeBapCombi.class.getDeclaredField("eventListener");
            evField.setAccessible(true);
            evField.set(combi, evListener);
            Class<?> cacheClass = Class.forName("de.audi.app.terminalmode.combi.TerminalModeBapCombi$CachingEventListener");
            Constructor<?> cacheCtor = cacheClass.getDeclaredConstructors()[0];
            cacheCtor.setAccessible(true);
            Object[] cacheArgs = new Object[cacheCtor.getParameterTypes().length];
            for (int i = 0; i < cacheArgs.length; i++) {
                if (cacheCtor.getParameterTypes()[i] == TerminalModeBapCombi.class) cacheArgs[i] = combi;
            }
            Object cache = cacheCtor.newInstance(cacheArgs);
            Method cacheUpdate = cacheClass.getDeclaredMethod("updateNowPlayingData", TrackDataChangedEvent.class);
            Method replay = cacheClass.getDeclaredMethod("sendCachedEvents");
            Method clearCache = cacheClass.getDeclaredMethod("clearCachedEvents");
            cacheUpdate.setAccessible(true); replay.setAccessible(true); clearCache.setAccessible(true);
            cacheUpdate.invoke(cache, busTracks.get(0));
            cacheUpdate.invoke(cache, busTracks.get(1));
            replay.invoke(cache);
            check(stations.size() == 7 && "".equals(stations.get(6).getPrimaryInformation()),
                "focus regain replayed stale cached metadata");
            clearCache.invoke(cache);
            replay.invoke(cache);
            check(stations.size() == 7, "session reset replayed old cached events");

            /* Session reset clears state so a new session starts clean */
            resetCoverMerge.invoke(evListener, new Object[0]);
            check("".equals(currentTitleField.get(evListener)), "resetCoverMerge did not clear currentTitle");

            int base = stations.size();
            updateTrack.invoke(evListener, new TrackDataChangedEvent("Song C", 0, "", "Artist B", "", ""));
            check(stations.size() == base+1, "first partial track must publish immediately");
            CombiBAPCurrentStationInfo c = stations.get(base);
            check("Song C".equals(c.getPrimaryInformation()) && "Artist B".equals(c.getSecondaryInformation())
                    && c.getTertiaryInformationType() == 0 && c.getPictureURL() == null,
                    "immediate track text inherited stale album or art");
            applyCoverArt.invoke(evListener); // previous song's queued notification
            check(stations.size() == base+1, "unrelated art republished text-only station");
            artwork("Song C", 7); // same CRC as B, different owner
            applyCoverArt.invoke(evListener);
            CombiBAPCurrentStationInfo withArt = stations.get(base+1);
            check(withArt.getPictureURL() != null && withArt.getTertiaryInformationType() == 0,
                    "artwork waited for album");
            updateTrack.invoke(evListener, new TrackDataChangedEvent("Song C", 5000, "Album C", "Artist B", "", ""));
            check("Album C".equals(stations.get(base+2).getTertiaryInformation())
                    && stations.get(base+2).getPictureID() == withArt.getPictureID(),
                    "late album changed the cover or failed to publish");
            updateTrack.invoke(evListener, new TrackDataChangedEvent("Song D", 9000, "Невідомий альбом", "Artist B", "", ""));
            check("Невідомий альбом".equals(stations.get(base+3).getTertiaryInformation())
                    && stations.get(base+3).getPictureURL() == null, "album waited for artwork");
            artwork("Song E", 12);
            applyCoverArt.invoke(evListener);
            check(stations.size() == base+4, "early E artwork attached to D");
            updateTrack.invoke(evListener, new TrackDataChangedEvent("Song E", 0, "", "Artist B", "", ""));
            check("Song E".equals(stations.get(base+4).getPrimaryInformation())
                    && stations.get(base+4).getPictureURL() != null, "early E artwork lost");
            resetCoverMerge.invoke(evListener);
            applyCoverArt.invoke(evListener);
            check(stations.size() == base+5, "queued art crossed the session boundary");

            /* 2b. With the stock delayed dispatcher a track change keeps the previous picture
             *     until the real artwork arrives or the hold expires. Live MU1316 sequence:
             *     clear, placeholder, real artwork, all within 0.7 s. */
            final List<Runnable> holds = new ArrayList<Runnable>();
            final List<Long> holdMs = new ArrayList<Long>();
            final DispatcherBase holdDispatcher = new DispatcherBase(null, null, null, null) {
                public Job execute(Object job) { ((Runnable)job).run(); return null; }
                public Job execute(Object job, long delay) {
                    holds.add((Runnable)job);
                    holdMs.add(Long.valueOf(delay));
                    return null;
                }
            };
            Field contextField = TerminalModeBapCombi.class.getDeclaredField("context");
            contextField.setAccessible(true);
            contextField.set(combi, Proxy.newProxyInstance(contextField.getType().getClassLoader(),
                new Class[]{contextField.getType()},
                (p, m, a) -> "getDispatcher".equals(m.getName()) ? holdDispatcher : null));
            CoverArt.getInstance().resetSession();
            int h = stations.size();
            updateTrack.invoke(evListener, new TrackDataChangedEvent("Hold A", 0, "", "Artist B", "", ""));
            artworkAt("Hold A", 30, false);
            applyCoverArt.invoke(evListener);
            check(stations.size() == h+2 && holds.isEmpty()
                    && "/tmp/coverart_30.png".equals(stations.get(h+1).getPictureURL()),
                "first artwork must attach without a hold");
            int pictureA = stations.get(h+1).getPictureID();

            artwork("Hold A", 0);                       /* native clear on the new title */
            applyCoverArt.invoke(evListener);
            check(stations.size() == h+2 && holds.size() == 1 && holdMs.get(0).longValue() == 1500L,
                "clear must start one 1500 ms hold and send nothing");
            updateTrack.invoke(evListener, new TrackDataChangedEvent("Hold B", 0, "", "Artist B", "", ""));
            check(stations.size() == h+3 && "Hold B".equals(stations.get(h+2).getPrimaryInformation())
                    && "/tmp/coverart_30.png".equals(stations.get(h+2).getPictureURL())
                    && stations.get(h+2).getPictureID() == pictureA && holds.size() == 1,
                "track change flashed through the default picture");
            artworkAt("Hold B", 40, true);              /* iOS placeholder */
            applyCoverArt.invoke(evListener);
            check(stations.size() == h+3 && holds.size() == 1, "placeholder replaced the held picture");
            artworkAt("Hold B", 50, false);             /* real artwork */
            applyCoverArt.invoke(evListener);
            check(stations.size() == h+4 && "/tmp/coverart_50.png".equals(stations.get(h+3).getPictureURL())
                    && stations.get(h+3).getPictureID() != pictureA
                    && "Hold B".equals(stations.get(h+3).getPrimaryInformation()),
                "real artwork must end the hold at once");
            holds.remove(0).run();
            check(stations.size() == h+4, "cancelled hold fired");

            /* Track without artwork: text arrives first, the hold expires, default picture. */
            updateTrack.invoke(evListener, new TrackDataChangedEvent("Hold C", 0, "", "Artist B", "", ""));
            check(stations.size() == h+5 && stations.get(h+4).getPictureURL() != null && holds.size() == 1,
                "text-first track change flashed through the default picture");
            artwork("Hold B", 0);
            applyCoverArt.invoke(evListener);
            check(stations.size() == h+5 && holds.size() == 1, "clear during a hold must not restart it");
            holds.remove(0).run();
            check(stations.size() == h+6 && stations.get(h+5).getPictureURL() == null
                    && "Hold C".equals(stations.get(h+5).getPrimaryInformation()),
                "expired hold kept stale artwork on a track without artwork");

            /* A placeholder with no successor is shown once the hold expires. */
            artworkAt("Hold C", 60, true);
            applyCoverArt.invoke(evListener);
            check(stations.size() == h+6 && holds.size() == 1, "placeholder shown without waiting");
            holds.remove(0).run();
            check(stations.size() == h+7 && "/tmp/coverart_60.png".equals(stations.get(h+6).getPictureURL()),
                "placeholder without successor never shown");

            /* Transient empty TrackData during a track skip holds metadata + artwork
             * for 2500 ms so VC does not flash "Unknown"; arriving track cancels it, and
             * a genuine stop without replacement clears both after 2500 ms. */
            updateTrack.invoke(evListener, new TrackDataChangedEvent("", 0, "", "", "", ""));
            check(stations.size() == h+7 && holds.size() == 1
                    && holdMs.get(holdMs.size() - 1).longValue() == 2500L,
                "empty metadata must schedule a 2500 ms debounce instead of flashing VC immediately");
            artwork("Hold C", 0);
            applyCoverArt.invoke(evListener);
            check(stations.size() == h+7, "empty-track artwork clear flushed early during 2500 ms hold");
            updateTrack.invoke(evListener, new TrackDataChangedEvent("Hold C2", 0, "", "Artist B", "", ""));
            check(stations.size() == h+8 && "Hold C2".equals(stations.get(h+7).getPrimaryInformation()),
                "next track after transient skip must update VC immediately");
            /* Previous track had coverart_60.png so Hold C2 started a 1500 ms cover hold too. */
            holds.remove(0).run(); /* expired/cancelled 2500 ms empty-track debounce */
            check(stations.size() == h+8, "cancelled 2500 ms empty-track debounce still cleared VC");
            artworkAt("Hold C2", 65, false);
            applyCoverArt.invoke(evListener);
            holds.remove(0).run(); /* cancelled 1500 ms cover hold */
            check(holds.isEmpty(), "expected empty holds before genuine stop");

            updateTrack.invoke(evListener, new TrackDataChangedEvent("", 0, "", "", "", ""));
            check(stations.size() == h+9 && holds.size() == 1
                    && holdMs.get(holdMs.size() - 1).longValue() == 2500L,
                "genuine stop must schedule 2500 ms empty-track debounce");
            holds.remove(0).run();
            check(stations.size() == h+10 && "".equals(stations.get(h+9).getPrimaryInformation())
                    && stations.get(h+9).getPrimaryInformationType() == 0
                    && stations.get(h+9).getPictureURL() == null,
                "expired 2500 ms empty-track debounce must clear metadata and picture");

            /* A session boundary cancels a pending hold and empty-track debounce. */
            updateTrack.invoke(evListener, new TrackDataChangedEvent("Hold D", 0, "", "Artist B", "", ""));
            artworkAt("Hold D", 70, false);
            applyCoverArt.invoke(evListener);

            /* Issue #145: live lyric relabel keeps the same picture ID/URL without
             * flashing or expiring the hold in both EVT-first and DSI-first arrival orders. */
            int lyricPicId = stations.get(stations.size() - 1).getPictureID();
            /* Order 1: EVT_COVERART relabel arrives before DSI TrackData. */
            artworkAt("Hold D Lyric 1", 70, false);
            applyCoverArt.invoke(evListener);
            check(holds.size() == 1, "EVT-first lyric relabel must hold until DSI catches up");
            int beforeLyric1 = stations.size();
            updateTrack.invoke(evListener, new TrackDataChangedEvent("Hold D Lyric 1", 0, "", "Artist B", "", ""));
            check(stations.size() == beforeLyric1 + 1
                    && "Hold D Lyric 1".equals(stations.get(beforeLyric1).getPrimaryInformation())
                    && "/tmp/coverart_70.png".equals(stations.get(beforeLyric1).getPictureURL())
                    && stations.get(beforeLyric1).getPictureID() == lyricPicId,
                "EVT-first lyric relabel lost or changed artwork");
            holds.remove(0).run();
            check(stations.size() == beforeLyric1 + 1, "cancelled EVT-first lyric hold still fired");

            /* Order 2: DSI TrackData arrives before EVT_COVERART relabel. */
            int beforeLyric2 = stations.size();
            updateTrack.invoke(evListener, new TrackDataChangedEvent("Hold D Lyric 2", 0, "", "Artist B", "", ""));
            check(stations.size() == beforeLyric2 + 1 && holds.size() == 1
                    && "/tmp/coverart_70.png".equals(stations.get(beforeLyric2).getPictureURL())
                    && stations.get(beforeLyric2).getPictureID() == lyricPicId,
                "DSI-first lyric relabel flashed default picture");
            artworkAt("Hold D Lyric 2", 70, false);
            applyCoverArt.invoke(evListener);
            check(stations.size() == beforeLyric2 + 1,
                "matching EVT_COVERART confirmation emitted redundant station update");
            holds.remove(0).run();
            check(stations.size() == beforeLyric2 + 1, "cancelled DSI-first lyric hold still fired");

            updateTrack.invoke(evListener, new TrackDataChangedEvent("Hold E", 0, "", "Artist B", "", ""));
            int beforeReset = stations.size();
            check(holds.size() == 1 && stations.get(beforeReset-1).getPictureURL() != null, "no hold before reset");
            resetCoverMerge.invoke(evListener);
            holds.remove(0).run();
            check(stations.size() == beforeReset, "hold crossed the session boundary");
            contextField.set(combi, null);
        } finally {
            setCarPlayActive(false);
        }

        /* 3. YouTube Music & pause audio hold: CarPlay keeps mainAudio controller across
         *    type=103 teardowns and pauses, so transient updateMainAudioType(0) from media (2)
         *    is held instead of falling back to FM Radio.  After Phone/Siri (1/3/4) or
         *    explicit MMI borrow (id=1, owner=1), 0 is forwarded immediately. */
        final List<Runnable> delayedTasks = new ArrayList<Runnable>();
        final List<Long> delayedMs = new ArrayList<Long>();
        DispatcherBase testDispatcher = new DispatcherBase(null, null, null, null) {
            public Job execute(Object job) {
                ((Runnable)job).run();
                return null;
            }
            public Job execute(Object job, long delay) {
                delayedTasks.add((Runnable)job);
                delayedMs.add(Long.valueOf(delay));
                return null;
            }
        };
        final List<Integer> forwardedAudioTypes = new ArrayList<Integer>();
        ICarplayDSIControllerListener dioListener = (ICarplayDSIControllerListener)Proxy.newProxyInstance(
            ICarplayDSIControllerListener.class.getClassLoader(),
            new Class[]{ICarplayDSIControllerListener.class},
            (p, m, a) -> {
                if ("updateMainAudioType".equals(m.getName())) {
                    forwardedAudioTypes.add((Integer)a[0]);
                }
                return null;
            });
        DSICarplayListenerImpl audioListener = new DSICarplayListenerImpl(LOG, testDispatcher, bus, null);
        Field dioField = DSICarplayListenerImpl.class.getDeclaredField("dioDSIControllerListener");
        dioField.setAccessible(true);
        dioField.set(audioListener, dioListener);

        /* Track A starts media stream (type 2) */
        audioListener.updateMainAudioType(2, 1);
        check(forwardedAudioTypes.size() == 1 && forwardedAudioTypes.get(0).intValue() == 2,
            "initial updateMainAudioType(2) must be forwarded immediately");

        /* Track skip or pause sends 0 while media is held: must neither forward nor start a release timer */
        audioListener.updateMainAudioType(0, 1);
        check(forwardedAudioTypes.size() == 1 && delayedTasks.isEmpty(),
            "updateMainAudioType(0) while CarPlay media active must stay held without FM fallback");

        /* Track B reopens media stream (2) */
        audioListener.updateMainAudioType(2, 1);
        check(forwardedAudioTypes.size() == 2 && forwardedAudioTypes.get(1).intValue() == 2,
            "reopened stream updateMainAudioType(2) must be forwarded immediately for ACK");

        /* Siri / Phone (4) followed by 0 must forward 0 immediately so speech/phone connections release */
        audioListener.updateMainAudioType(4, 1);
        audioListener.updateMainAudioType(0, 1);
        check(forwardedAudioTypes.size() == 4
                && forwardedAudioTypes.get(2).intValue() == 4
                && forwardedAudioTypes.get(3).intValue() == 0,
            "updateMainAudioType(0) after speech/phone must forward immediately");

        /* Explicit MMI borrow/take of RESOURCE_MAIN_AUDIO (id=1, owner=1) allows 0 immediately */
        audioListener.updateMainAudioType(2, 1);
        Method trackReq = DSICarplayListenerImpl.class.getDeclaredMethod(
            "trackRequestedScreenOwner", new Class[]{IDSIResource[].class});
        trackReq.setAccessible(true);
        IDSIResource mmiAudioTake = (IDSIResource)Proxy.newProxyInstance(
            IDSIResource.class.getClassLoader(),
            new Class[]{IDSIResource.class},
            (p, m, a) -> {
                if ("getDSIResourceId".equals(m.getName())) return Integer.valueOf(1);
                if ("getOwner".equals(m.getName())) return Integer.valueOf(1);
                return Integer.valueOf(0);
            });
        trackReq.invoke(audioListener, new Object[]{new IDSIResource[]{mmiAudioTake}});
        audioListener.updateMainAudioType(0, 1);
        check(forwardedAudioTypes.size() == 6 && forwardedAudioTypes.get(5).intValue() == 0 && delayedTasks.isEmpty(),
            "updateMainAudioType(0) after explicit MMI audio borrow must be forwarded immediately");

        /* 4. ReleaseAudioFocus holds entertainment focus during an active CarPlay session
         *    (e.g. pause after Siri/call) and releases to lastAudioContext only on genuine
         *    disconnect or non-CarPlay (Android Auto) devices. */
        final int[] releasedCount = new int[]{0};
        final TMDevice[] focusDev = new TMDevice[]{
            new TMDevice(new TMDeviceID("cp-rel", SmartphoneManager.SmartphoneType.CARPLAY))
        };
        Field connStateField = TMDevice.class.getDeclaredField("connectionState");
        connStateField.setAccessible(true);
        connStateField.set(focusDev[0], TMDevice.ConnectionState.ACTIVE);
        final Boolean[] serviceStarted = new Boolean[]{Boolean.TRUE};
        final ReadOnlyProperty svcStartedProp = (ReadOnlyProperty)Proxy.newProxyInstance(
            ReadOnlyProperty.class.getClassLoader(),
            new Class[]{ReadOnlyProperty.class},
            (p, m, a) -> "get".equals(m.getName()) ? serviceStarted[0] : null);
        final IStateHandler mockStateHandler = (IStateHandler)Proxy.newProxyInstance(
            IStateHandler.class.getClassLoader(),
            new Class[]{IStateHandler.class},
            (p, m, a) -> "getServiceStartedProperty".equals(m.getName()) ? svcStartedProp : null);
        final IAudioManager mockFocusAudioMgr = (IAudioManager)Proxy.newProxyInstance(
            IAudioManager.class.getClassLoader(),
            new Class[]{IAudioManager.class},
            (p, m, a) -> {
                if ("hasAudioFocus".equals(m.getName())) return Boolean.TRUE;
                if ("releaseAudioFocus".equals(m.getName())) { releasedCount[0]++; return null; }
                return null;
            });
        final IDeviceManager mockDevMgr = (IDeviceManager)Proxy.newProxyInstance(
            IDeviceManager.class.getClassLoader(),
            new Class[]{IDeviceManager.class},
            (p, m, a) -> "getActiveDevice".equals(m.getName()) ? focusDev[0] : null);
        final ITerminalLogger mockLogger = (ITerminalLogger)Proxy.newProxyInstance(
            ITerminalLogger.class.getClassLoader(),
            new Class[]{ITerminalLogger.class},
            (p, m, a) -> LOG);
        final IContext focusCtx = (IContext)Proxy.newProxyInstance(
            IContext.class.getClassLoader(),
            new Class[]{IContext.class},
            (p, m, a) -> {
                if ("getLogger".equals(m.getName())) return mockLogger;
                if ("getAudioManager".equals(m.getName())) return mockFocusAudioMgr;
                if ("getDeviceManager".equals(m.getName())) return mockDevMgr;
                if ("get".equals(m.getName()) && a != null && a[0] == IStateHandler.class) return mockStateHandler;
                if ("getDispatcher".equals(m.getName())) return testDispatcher;
                return null;
            });
        CommandListManager clm = (CommandListManager)U.allocateInstance(CommandListManager.class);
        CommandList focusCmdList = new CommandList(clm) { public void commandFinished() { } };
        ReleaseAudioFocus raf = new ReleaseAudioFocus(focusCtx);
        raf.setCommandList(focusCmdList);
        raf.execute();
        check(releasedCount[0] == 0, "active CarPlay session must hold audio focus instead of falling back to FM");

        /* Service stopped (CleaningUp -> StopService): real disconnect must release focus */
        serviceStarted[0] = Boolean.FALSE;
        raf = new ReleaseAudioFocus(focusCtx);
        raf.setCommandList(focusCmdList);
        raf.execute();
        check(releasedCount[0] == 1, "stopped CarPlay service disconnect must release audio focus");

        /* Inactive CarPlay device (CleaningUpAndDetaching -> NOT_ATTACHED): must release focus */
        serviceStarted[0] = Boolean.TRUE;
        connStateField.set(focusDev[0], TMDevice.ConnectionState.NOT_ATTACHED);
        raf = new ReleaseAudioFocus(focusCtx);
        raf.setCommandList(focusCmdList);
        raf.execute();
        check(releasedCount[0] == 2, "detached CarPlay disconnect must release audio focus to last known");

        /* Active Android Auto device keeps stock release behavior */
        focusDev[0] = new TMDevice(new TMDeviceID("aa-rel", SmartphoneManager.SmartphoneType.ANDROIDAUTO2));
        connStateField.set(focusDev[0], TMDevice.ConnectionState.ACTIVE);
        raf = new ReleaseAudioFocus(focusCtx);
        raf.setCommandList(focusCmdList);
        raf.execute();
        check(releasedCount[0] == 3, "Android Auto must keep stock releaseAudioFocus behavior");
        delayedTasks.clear();

        /* 4. Wireless CarPlay direct ACTIVE (skipping ACTIVATING) must still send
         *    updateActiveSource(37, ...), deduplicate repeat ACTIVE, replay on late
         *    bapService bind, and re-send after disconnect. */
        final List<Integer> activeSources = new ArrayList<Integer>();
        TerminalModeBapCombi srcCombi = (TerminalModeBapCombi)U.allocateInstance(TerminalModeBapCombi.class);
        CombiBAPServiceTerminalMode bapSrcProxy = (CombiBAPServiceTerminalMode)Proxy.newProxyInstance(
            CombiBAPServiceTerminalMode.class.getClassLoader(),
            new Class[]{CombiBAPServiceTerminalMode.class},
            (p, m, a) -> {
                if ("updateActiveSource".equals(m.getName())) activeSources.add((Integer)a[0]);
                return null;
            });
        bapField.set(srcCombi, bapSrcProxy);
        Method ensureSrc = TerminalModeBapCombi.class.getDeclaredMethod(
            "ensureActiveSourceSent", new Class[]{int.class, boolean.class, String.class});
        ensureSrc.setAccessible(true);
        Method clearSrc = TerminalModeBapCombi.class.getDeclaredMethod("clearActiveSourceTracking", new Class[0]);
        clearSrc.setAccessible(true);
        check(Boolean.TRUE.equals(ensureSrc.invoke(srcCombi, new Object[]{Integer.valueOf(37), Boolean.FALSE, "ACTIVE"})),
            "direct ACTIVE without ACTIVATING must send ActiveSource 37");
        check(activeSources.size() == 1 && activeSources.get(0).intValue() == 37,
            "ActiveSource 37 not delivered");
        check(Boolean.FALSE.equals(ensureSrc.invoke(srcCombi, new Object[]{Integer.valueOf(37), Boolean.FALSE, "ACTIVE"})),
            "repeat ACTIVE for same service/source must deduplicate");
        check(activeSources.size() == 1, "duplicate ActiveSource sent");
        clearSrc.invoke(srcCombi, new Object[0]);
        check(Boolean.TRUE.equals(ensureSrc.invoke(srcCombi, new Object[]{Integer.valueOf(37), Boolean.FALSE, "ACTIVE"})),
            "reconnect after disconnect must re-send ActiveSource 37");
        check(activeSources.size() == 2 && activeSources.get(1).intValue() == 37,
            "ActiveSource 37 not re-sent after disconnect");

        /* 5. A dropped session, a shutdown or a boot focus hold must blank the last track
         *    on the VC, once, and only while TerminalMode owns the audio focus. */
        final List<CombiBAPCurrentStationInfo> blanks = new ArrayList<CombiBAPCurrentStationInfo>();
        final int[] positions = {0};
        TerminalModeBapCombi clrCombi = (TerminalModeBapCombi)U.allocateInstance(TerminalModeBapCombi.class);
        lcField.set(clrCombi, LOG);
        bapField.set(clrCombi, (CombiBAPServiceTerminalMode)Proxy.newProxyInstance(
            CombiBAPServiceTerminalMode.class.getClassLoader(),
            new Class[]{CombiBAPServiceTerminalMode.class},
            (p, m, a) -> {
                if ("updateCurrentStation".equals(m.getName())) blanks.add((CombiBAPCurrentStationInfo)a[0]);
                if ("updatePlayPosition".equals(m.getName())) positions[0]++;
                return null;
            }));
        for (int i = 0; i < ctorArgs.length; i++) {
            if (evCtor.getParameterTypes()[i] == TerminalModeBapCombi.class) ctorArgs[i] = clrCombi;
        }
        Object clrListener = evCtor.newInstance(ctorArgs);
        Field evField = TerminalModeBapCombi.class.getDeclaredField("eventListener");
        evField.setAccessible(true);
        U.putObject(clrCombi, U.objectFieldOffset(evField), clrListener);
        Field focusField = TerminalModeBapCombi.class.getDeclaredField("audioFocusActive");
        focusField.setAccessible(true);
        Method clearOwned = TerminalModeBapCombi.class.getDeclaredMethod("clearClusterIfOwned", new Class[]{String.class});
        clearOwned.setAccessible(true);
        Method suspend = evClass.getDeclaredMethod("suspendPresentation", new Class[0]);
        suspend.setAccessible(true);
        TrackDataChangedEvent song = new TrackDataChangedEvent.Builder()
            .setTitle("Last Song").setArtist("Artist B").setAlbum("Album B").build();
        setCarPlayActive(true);
        try {
            focusField.setBoolean(clrCombi, true);
            updateTrack.invoke(clrListener, new Object[]{song});
            check(blanks.size() == 1 && "Last Song".equals(blanks.get(0).getPrimaryInformation()),
                "track did not reach the VC");
            focusField.setBoolean(clrCombi, false);
            clearOwned.invoke(clrCombi, new Object[]{"disconnect"});
            check(blanks.size() == 1, "clear overwrote the station of the source that took the focus");
            focusField.setBoolean(clrCombi, true);
            suspend.invoke(clrListener, new Object[0]);
            clearOwned.invoke(clrCombi, new Object[]{"disconnect"});
            check(blanks.size() == 2 && "".equals(blanks.get(1).getPrimaryInformation())
                    && "".equals(blanks.get(1).getSecondaryInformation())
                    && blanks.get(1).getPictureURL() == null && positions[0] == 1,
                "disconnect left the last track on the VC");
            check("".equals(currentTitleField.get(clrListener)), "clear retained the title internally");
            clearOwned.invoke(clrCombi, new Object[]{"detached"});
            clearOwned.invoke(clrCombi, new Object[]{"deinit"});
            check(blanks.size() == 2 && positions[0] == 1, "blank station sent more than once");
            Method resume = evClass.getDeclaredMethod("resumePresentation", new Class[0]);
            resume.setAccessible(true);
            resume.invoke(clrListener, new Object[0]);
            updateTrack.invoke(clrListener, new Object[]{song});
            clearOwned.invoke(clrCombi, new Object[]{"disconnect"});
            check(blanks.size() == 4 && "Last Song".equals(blanks.get(2).getPrimaryInformation())
                    && "".equals(blanks.get(3).getPrimaryInformation()),
                "clear did not re-arm after new metadata");
        } finally {
            setCarPlayActive(false);
        }
        /* Boot focus hold: nothing was ever sent in this JVM, the VC still gets one blank. */
        blanks.clear();
        Object bootListener = evCtor.newInstance(ctorArgs);
        U.putObject(clrCombi, U.objectFieldOffset(evField), bootListener);
        clearOwned.invoke(clrCombi, new Object[]{"focus without session"});
        clearOwned.invoke(clrCombi, new Object[]{"service without session"});
        check(blanks.size() == 1 && "".equals(blanks.get(0).getPrimaryInformation()),
            "boot focus hold did not blank the VC exactly once");

        /* 6. SourceList (FctID 32) / playbackApp name sync & SourceState (FctID 20) Seek/Normal. */
        final List<String> sourceNames = new ArrayList<String>();
        final List<int[]> sourceStates = new ArrayList<int[]>();
        TerminalModeBapCombi mediaCombi = (TerminalModeBapCombi)U.allocateInstance(TerminalModeBapCombi.class);
        lcField.set(mediaCombi, LOG);
        bapField.set(mediaCombi, (CombiBAPServiceTerminalMode)Proxy.newProxyInstance(
            CombiBAPServiceTerminalMode.class.getClassLoader(),
            new Class[]{CombiBAPServiceTerminalMode.class},
            (p, m, a) -> {
                if ("updateSourceListTerminalMode".equals(m.getName())) {
                    CombiBAPAudioSource[][] srcs = (CombiBAPAudioSource[][])a[1];
                    sourceNames.add(srcs[0][0].getName());
                } else if ("updateActiveSourceState".equals(m.getName())) {
                    sourceStates.add(new int[]{((Integer)a[0]).intValue(), ((Integer)a[1]).intValue()});
                }
                return null;
            }));
        Object mediaListener = evCtor.newInstance(ctorArgs);
        for (int i = 0; i < ctorArgs.length; i++) {
            if (evCtor.getParameterTypes()[i] == TerminalModeBapCombi.class) ctorArgs[i] = mediaCombi;
        }
        mediaListener = evCtor.newInstance(ctorArgs);
        U.putObject(mediaCombi, U.objectFieldOffset(evField), mediaListener);
        Field activeInstField = TerminalModeBapCombi.class.getDeclaredField("activeInstance");
        activeInstField.setAccessible(true);
        activeInstField.set(null, mediaCombi);
        setCarPlayActive(true);
        try {
            ensureSrc.invoke(mediaCombi, new Object[]{Integer.valueOf(37), Boolean.FALSE, "ACTIVE"});
            check(sourceNames.size() == 1 && "Apple CarPlay".equals(sourceNames.get(0)),
                "initial SourceList name should be Apple CarPlay");
            TerminalModeBapCombi.onCarPlayPlaybackAppChanged("Spotify");
            check(sourceNames.size() == 2 && "Spotify".equals(sourceNames.get(1)),
                "playbackApp change should update SourceList name to Spotify");
            TerminalModeBapCombi.onCarPlayPlaybackAppChanged("Spotify");
            check(sourceNames.size() == 2, "duplicate playbackApp should not re-send SourceList");
            clearSrc.invoke(mediaCombi, new Object[0]);
            ensureSrc.invoke(mediaCombi, new Object[]{Integer.valueOf(37), Boolean.FALSE, "ACTIVE"});
            check(sourceNames.size() == 3 && "Apple CarPlay".equals(sourceNames.get(2)),
                "disconnect must reset playbackApp back to Apple CarPlay");

            Method updatePlaybackInfo = evClass.getDeclaredMethod(
                "updatePlaybackInfo", new Class[]{PlaybackInfoChangedEvent.class});
            updatePlaybackInfo.setAccessible(true);
            updatePlaybackInfo.invoke(mediaListener, new Object[]{
                new PlaybackInfoChangedEvent(PlaybackInfoChangedEvent.PlaybackState.SEEKFORWARD)});
            check(sourceStates.size() == 1 && sourceStates.get(0)[0] == 6 && sourceStates.get(0)[1] == 1,
                "SEEKFORWARD must publish SourceState(6, 1)");
            updatePlaybackInfo.invoke(mediaListener, new Object[]{
                new PlaybackInfoChangedEvent(PlaybackInfoChangedEvent.PlaybackState.SEEKBACKWARD)});
            check(sourceStates.size() == 1, "SEEKBACKWARD after SEEKFORWARD keeps same SourceState(6)");
            updatePlaybackInfo.invoke(mediaListener, new Object[]{
                new PlaybackInfoChangedEvent(PlaybackInfoChangedEvent.PlaybackState.PLAYING)});
            check(sourceStates.size() == 2 && sourceStates.get(1)[0] == 0 && sourceStates.get(1)[1] == 0,
                "PLAYING must restore SourceState(0, 0)");
            updatePlaybackInfo.invoke(mediaListener, new Object[]{
                new PlaybackInfoChangedEvent(PlaybackInfoChangedEvent.PlaybackState.SEEKBACKWARD)});
            check(sourceStates.size() == 3 && sourceStates.get(2)[0] == 6 && sourceStates.get(2)[1] == 1,
                "SEEKBACKWARD must publish SourceState(6, 1)");
            focusField.setBoolean(mediaCombi, true);
            clearOwned.invoke(mediaCombi, new Object[]{"disconnect"});
            check(sourceStates.size() == 4 && sourceStates.get(3)[0] == 0 && sourceStates.get(3)[1] == 0,
                "disconnect mid-seek must reset SourceState(0, 0)");
        } finally {
            activeInstField.set(null, null);
            setCarPlayActive(false);
        }

        System.out.println("NowPlayingClearTest: metadata/artwork clears, cache replay, artwork hold across track changes, active source sync, SourceList/playbackApp, SourceState seek/normal, cluster blank on disconnect/boot, and mainAudioType skip guard PASS");
    }
}
