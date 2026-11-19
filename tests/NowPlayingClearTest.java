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
import de.audi.atip.interapp.combi.bap.audio.data.CombiBAPCurrentStationInfo;
import de.audi.atip.log.LogChannel;
import de.esolutions.fw.util.commons.job.DispatcherBase;
import de.esolutions.fw.util.commons.job.Job;
import de.audi.app.terminalmode.combi.TerminalModeBapCombi;
import de.audi.app.terminalmode.dsi.IDSIResource;
import de.audi.app.terminalmode.dsi.carplay.CarplayDSILifecycleController.DSICarplayListenerImpl;
import de.audi.app.terminalmode.dsi.carplay.ICarplayDSIControllerListener;
import de.audi.app.terminalmode.events.IEventBus;
import de.audi.app.terminalmode.events.TrackDataChangedEvent;
import de.audi.app.terminalmode.events.TrackPlayPositionEvent;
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
        connector.focused = false;
        mux.requestPicture(0);
        connector.focused = true;
        mux.requestPicture(42, 21);
        check(forwarded.size() == 2 && forwarded.get(0) == 0 && forwarded.get(1) == 42,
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
        } finally {
            setCarPlayActive(false);
        }

        /* 3. YouTube Music tears down its realtime AirPlay stream (updateMainAudioType(0))
         *    on every track skip and opens a new stream (updateMainAudioType(2)) 250-710ms
         *    later. Verify that transient updateMainAudioType(0) is deferred and cancelled
         *    when updateMainAudioType(2) arrives within 1500ms, whereas a genuine stop
         *    forwards 0 after the timer expires. */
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

        /* User skips to Track B in YouTube Music: stream torn down (0), then reopened (2) 300ms later */
        audioListener.updateMainAudioType(0, 1);
        check(forwardedAudioTypes.size() == 1,
            "transient updateMainAudioType(0) on track skip must not be forwarded immediately");
        check(delayedTasks.size() == 1 && delayedMs.get(0).longValue() == 1500L,
            "updateMainAudioType(0) must schedule 1500ms deferred task");

        audioListener.updateMainAudioType(2, 1);
        check(forwardedAudioTypes.size() == 2 && forwardedAudioTypes.get(1).intValue() == 2,
            "reopened stream updateMainAudioType(2) must be forwarded immediately for ACK");

        /* When the 1500ms timer later fires, the deferred 0 must be cancelled */
        delayedTasks.remove(0).run();
        check(forwardedAudioTypes.size() == 2,
            "cancelled deferred updateMainAudioType(0) must not fire after stream reopened");

        /* Genuine playback stop: updateMainAudioType(0) with no new stream forwards after 1500ms */
        audioListener.updateMainAudioType(0, 1);
        check(delayedTasks.size() == 1, "second stop must schedule deferred task");
        delayedTasks.remove(0).run();
        check(forwardedAudioTypes.size() == 3 && forwardedAudioTypes.get(2).intValue() == 0,
            "genuine stop must forward updateMainAudioType(0) after 1500ms");

        /* Explicit MMI borrow/take of RESOURCE_MAIN_AUDIO (id=1, owner=1) forwards 0 immediately */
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
        check(forwardedAudioTypes.size() == 5 && forwardedAudioTypes.get(4).intValue() == 0 && delayedTasks.isEmpty(),
            "updateMainAudioType(0) after explicit MMI audio borrow must be forwarded immediately");

        System.out.println("NowPlayingClearTest: metadata/artwork clears, cache replay, and mainAudioType skip guard PASS");
    }
}
