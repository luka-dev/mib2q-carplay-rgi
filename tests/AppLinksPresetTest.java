import com.luka.carplay.applinks.AppLinksManager;
import com.luka.carplay.applinks.CarPlayPresetHandler;
import com.luka.carplay.bus.CarplayBus;
import de.audi.app.terminalmode.SmartphoneManager;
import de.audi.app.terminalmode.device.TMDevice;
import de.audi.app.terminalmode.device.TMDeviceID;
import de.audi.atip.hmi.model.PresetListRow;
import de.audi.atip.preset.DefinitionRequest;
import de.audi.atip.preset.ExecuteRequest;
import de.audi.atip.preset.IPresetManager;
import de.audi.atip.preset.Preset;
import java.io.File;
import java.io.FileOutputStream;
import java.io.Serializable;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

public final class AppLinksPresetTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static final class CapturingPM implements InvocationHandler {
        int defResult = -999;
        Serializable defData;
        PresetListRow defPreview;
        int defExecType = -1;
        int execResult = -999;

        IPresetManager proxy() {
            return (IPresetManager) Proxy.newProxyInstance(
                IPresetManager.class.getClassLoader(),
                new Class<?>[]{ IPresetManager.class },
                this
            );
        }

        public Object invoke(Object proxy, Method method, Object[] args) {
            String name = method.getName();
            if ("responseDefine".equals(name)) {
                defResult = ((Integer) args[1]).intValue();
                defData = (Serializable) args[2];
                defPreview = (PresetListRow) args[3];
                defExecType = ((Integer) args[4]).intValue();
            } else if ("responseExecute".equals(name)) {
                execResult = ((Integer) args[1]).intValue();
            }
            Class<?> rt = method.getReturnType();
            if (rt == boolean.class) return Boolean.FALSE;
            if (rt == int.class) return Integer.valueOf(0);
            return null;
        }
    }

    public static void main(String[] args) throws Exception {
        File tmp = Files.createTempDirectory("applinks-preset-test").toFile();
        File sessionTmp = Files.createTempDirectory("applinks-session-tmp").toFile();
        File iconsDir = new File(tmp, "icons");
        iconsDir.mkdirs();
        File wazePng = new File(iconsDir, "com.waze.iphone.png");
        try (FileOutputStream fos = new FileOutputStream(wazePng)) {
            fos.write(new byte[]{ (byte) 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a });
        }
        /* Flat file directly inside sessionTmp (no subdirs, matching QNX /tmp). */
        File spotifyTmpPng = new File(sessionTmp, AppLinksManager.TEMP_ICON_PREFIX + "com.spotify.client.png");
        try (FileOutputStream fos = new FileOutputStream(spotifyTmpPng)) {
            fos.write(new byte[]{ (byte) 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a, 1, 2 });
        }

        AppLinksManager mgr = AppLinksManager.getInstance();
        mgr.setStorageRootForTest(tmp.getAbsolutePath());
        mgr.setTempDirForTest(sessionTmp.getAbsolutePath());
        check(mgr.getPhoneCount() == 0, "fresh temp root should have 0 phones");

        /* Test >32 apps arriving before TMDevice becomes active (pending claim flow). */
        StringBuilder sb = new StringBuilder();
        sb.append("state:i:2\ngen:i:1\nn:i:40\n");
        for (int i = 0; i < 40; i++) {
            String bundle = (i == 0) ? "com.waze.iphone"
                : (i == 1) ? "com.spotify.client"
                : "com.example.app" + i;
            String name = (i == 0) ? "Waze" : (i == 1) ? "Spotify" : ("App " + i);
            int cat = (i == 0) ? 2 : (i == 1 ? 3 : 0);
            sb.append("a.").append(i).append(":s:").append(cat).append('|')
              .append("deadbeef|").append(bundle).append('|').append(wazePng.getAbsolutePath())
              .append('|').append(name).append('\n');
        }
        byte[] payload = sb.toString().getBytes(StandardCharsets.UTF_8);
        mgr.onFrame(CarplayBus.EVT_APPLINKS_CATALOG, 0, payload, payload.length);

        TMDevice phone1 = new TMDevice(new TMDeviceID("AA:BB:CC:11:22:33", SmartphoneManager.SmartphoneType.CARPLAY));
        mgr.onDeviceChanged(phone1, true);
        check(mgr.getPhoneCount() == 1, "phone1 should claim pending catalog");
        AppLinksManager.PhoneProfile p1 = mgr.getActiveOrFirstPhone();
        check(p1 != null && p1.apps.length == 40, "all 40 apps must survive (>32 cap removed)");
        check("Waze".equals(p1.apps[0].displayName), "first app mismatch");

        /* Icon update event updates path cleanly. */
        byte[] iconEvt = ("bundle:s:com.spotify.client\nhash:s:12345678\npath:s:" + wazePng.getAbsolutePath() + "\n")
            .getBytes(StandardCharsets.UTF_8);
        mgr.onFrame(CarplayBus.EVT_APPLINKS_ICON, 0, iconEvt, iconEvt.length);
        AppLinksManager.AppEntry spotify = mgr.findApp(p1.phoneKey, "com.spotify.client");
        check(spotify != null && wazePng.getAbsolutePath().equals(spotify.iconPath),
            "icon event did not update iconPath");
        check(wazePng.getAbsolutePath().equals(mgr.resolveIconPath("com.waze.iphone")),
            "resolveIconPath should find existing png");
        check(spotifyTmpPng.getAbsolutePath().equals(mgr.resolveIconPath("com.spotify.client")),
            "resolveIconPath should fall back to transient /tmp icon while connected");
        String pinnedSpotify = mgr.pinIconForPreset("com.spotify.client");
        File pinnedSpotifyFile = new File(iconsDir, "com.spotify.client.png");
        check(pinnedSpotify != null && pinnedSpotifyFile.isFile(),
            "pinIconForPreset must copy transient icon to persistent icons dir");
        /* Sync pinned set to only Waze -> Spotify persistent icon must be removed, Waze kept. */
        mgr.syncPinnedIcons(new String[]{ "com.waze.iphone" });
        check(!pinnedSpotifyFile.exists() && wazePng.isFile(),
            "syncPinnedIcons must remove unpinned persistent icons and keep assigned ones");
        check(mgr.resolveIconPath("../etc/passwd") == null, "unsafe bundleId must be rejected");
        check(!AppLinksManager.isSafeBundleId("."), "dot bundleId must be rejected");
        check(!AppLinksManager.isSafeBundleId(".hidden"), "leading-dot bundleId must be rejected");

        /* H2.13: onDeviceChanged(false) must notify listeners, purge flat /tmp icons, and state!=2 must clear pendingApps. */
        final int[] listenerCalls = new int[]{ 0 };
        AppLinksManager.Listener l = new AppLinksManager.Listener() {
            public void onAppLinksUpdated() { listenerCalls[0]++; }
        };
        mgr.addListener(l);
        /* Verify handleIconFrame() notifies listeners when updating a pinned persistent icon. */
        File wazeFreshTmp = new File(sessionTmp, AppLinksManager.TEMP_ICON_PREFIX + "com.waze.iphone.png");
        try (FileOutputStream fos = new FileOutputStream(wazeFreshTmp)) {
            fos.write(new byte[]{ (byte) 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a, 9, 9 });
        }
        int beforeIconCalls = listenerCalls[0];
        byte[] wazeIconUpdate = ("bundle:s:com.waze.iphone\nhash:s:deadbeef\npath:s:"
            + wazeFreshTmp.getAbsolutePath() + "\n").getBytes(StandardCharsets.UTF_8);
        mgr.onFrame(CarplayBus.EVT_APPLINKS_ICON, 0, wazeIconUpdate, wazeIconUpdate.length);
        check(listenerCalls[0] > beforeIconCalls,
            "handleIconFrame must notify listeners when pinned icon updates from /tmp");
        int beforeDiscCalls = listenerCalls[0];
        mgr.onDeviceChanged(null, false);
        check(listenerCalls[0] > beforeDiscCalls, "disconnect must notify AppLinksManager listeners");
        check(!wazeFreshTmp.exists() && !spotifyTmpPng.exists(),
            "disconnect must purge flat /tmp/carplay_icon_* files while keeping persistent icons");
        check(wazePng.isFile(), "persistent pinned icon must survive disconnect");
        mgr.removeListener(l);

        /* C2.6: chunked catalog + flat dir/png expansion + state!=2 pendingApps clear. */
        File wazeTmpPng = new File(sessionTmp, AppLinksManager.TEMP_ICON_PREFIX + "com.waze.iphone.png");
        byte[] part0 = ("state:i:2\ngen:i:99\npart:i:0\nparts:i:2\ndir:s:" + sessionTmp.getAbsolutePath()
            + "\nn:i:1\na.0:s:2|h1|com.waze.iphone|png|Waze\n").getBytes(StandardCharsets.UTF_8);
        byte[] part1 = ("state:i:2\ngen:i:99\npart:i:1\nparts:i:2\ndir:s:" + sessionTmp.getAbsolutePath()
            + "\nn:i:1\na.0:s:4|h2|org.telegram.Telegraph||Telegram\n").getBytes(StandardCharsets.UTF_8);
        TMDevice phone2 = new TMDevice(new TMDeviceID("11:22:33:44:55:66", SmartphoneManager.SmartphoneType.CARPLAY));
        mgr.onDeviceChanged(phone2, true);
        mgr.onFrame(CarplayBus.EVT_APPLINKS_CATALOG, 0, part0, part0.length);
        check(mgr.getPhoneCount() == 1, "incomplete chunk 0/2 must not commit yet");
        mgr.onFrame(CarplayBus.EVT_APPLINKS_CATALOG, 0, part1, part1.length);
        check(mgr.getPhoneCount() == 2, "expected 2 independent phone profiles after chunk 1/2");
        AppLinksManager.AppEntry p2Waze = mgr.findApp("11_22_33_44_55_66", "com.waze.iphone");
        check(p2Waze != null && wazeTmpPng.getAbsolutePath().equals(p2Waze.iconPath),
            "compact png field must expand to flat tmp path with dir");

        /* H2.13: offline phone's distinct iconHash must not be mutated by active phone icon event. */
        byte[] p2IconEvt = ("bundle:s:com.waze.iphone\nhash:s:99999999\npath:s:" + wazePng.getAbsolutePath() + "\n")
            .getBytes(StandardCharsets.UTF_8);
        mgr.onFrame(CarplayBus.EVT_APPLINKS_ICON, 0, p2IconEvt, p2IconEvt.length);
        AppLinksManager.AppEntry p1WazeAfter = mgr.findApp(p1.phoneKey, "com.waze.iphone");
        check(p1WazeAfter != null && "deadbeef".equals(p1WazeAfter.iconHash),
            "offline phone iconHash must not be overwritten");

        /* Flush debounced icon save via disconnect before disk reload test. */
        mgr.onDeviceChanged(null, false);

        /* Verify state!=2 clears pendingApps before a new phone connects. */
        byte[] pendingCat = ("state:i:2\ngen:i:100\nn:i:1\na.0:s:2|aa|com.pending.test||Pending\n")
            .getBytes(StandardCharsets.UTF_8);
        byte[] clearCat = ("state:i:0\ngen:i:101\nn:i:0\n").getBytes(StandardCharsets.UTF_8);
        mgr.onFrame(CarplayBus.EVT_APPLINKS_CATALOG, 0, pendingCat, pendingCat.length);
        mgr.onFrame(CarplayBus.EVT_APPLINKS_CATALOG, 0, clearCat, clearCat.length);
        TMDevice phone3 = new TMDevice(new TMDeviceID("77:88:99:AA:BB:CC", SmartphoneManager.SmartphoneType.CARPLAY));
        mgr.onDeviceChanged(phone3, true);
        check(mgr.getPhoneCount() == 2, "state!=2 must clear pendingApps so phone3 does not claim stale catalog");
        mgr.onDeviceChanged(null, false);

        /* Persistence round-trip via phones.dat reload. */
        mgr.setStorageRootForTest(tmp.getAbsolutePath());
        AppLinksManager.PhoneProfile[] reloaded = mgr.getPhones();
        check(reloaded.length == 2, "phones.dat reload should preserve both phones");
        check(reloaded[0].apps.length == 40 || reloaded[1].apps.length == 40,
            "reloaded profiles lost full 40-app list");

        /* CarPlayPresetHandler helpers & headline pill mapping. */
        String data = CarPlayPresetHandler.encodePresetData("com.waze.iphone", 2);
        check("com.waze.iphone".equals(CarPlayPresetHandler.extractBundleId(data)), "extractBundleId");
        check(CarPlayPresetHandler.extractCategory(data) == 2, "extractCategory");
        check(CarPlayPresetHandler.headlineIconType(data) == Preset.EXECUTION_TYPE_NAVI,
            "Waze should map to Navi pill icon");
        check(CarPlayPresetHandler.headlineIconType(CarPlayPresetHandler.encodePresetData("com.spotify.client", 3))
            == Preset.EXECUTION_TYPE_MEDIA, "Spotify should map to Media pill icon");
        check(CarPlayPresetHandler.headlineIconType(CarPlayPresetHandler.encodePresetData("org.telegram.Telegraph", 4))
            == Preset.EXECUTION_TYPE_TELEPHONE, "Telegram should map to Phone pill icon");
        check(CarPlayPresetHandler.headlineIconType(CarPlayPresetHandler.encodePresetData("com.apple.Home", 0))
            == Preset.EXECUTION_TYPE_ONLINE, "Other app should map to Online pill icon");

        /* Real PresetPatch bytecode test on patched Preset class inside carplay_hook*.jar. */
        PresetListRow row = new PresetListRow();
        row.setMainLabel("Waze");
        row.setSubLabel("CarPlay");
        Preset carplayPreset = new Preset(
            Preset.TYPE_LIST,
            CarPlayPresetHandler.MODEL_APPLINKS_PICKER,
            0,
            row,
            data,
            CarPlayPresetHandler.EXECUTION_TYPE_CARPLAY
        );
        check(carplayPreset.getExecutionType() == CarPlayPresetHandler.EXECUTION_TYPE_CARPLAY,
            "Preset must accept EXECUTION_TYPE_CARPLAY=8");
        check(carplayPreset.getIconType() == Preset.EXECUTION_TYPE_NAVI,
            "Patched Preset.getIconType() must map execType=8 via headlineIconType()");

        /* Stock ObjectInputStream compatibility check on preset data payload. */
        java.io.ByteArrayOutputStream baos = new java.io.ByteArrayOutputStream();
        try (java.io.ObjectOutputStream oos = new java.io.ObjectOutputStream(baos)) {
            oos.writeObject(carplayPreset.getData());
        }
        try (java.io.ObjectInputStream ois = new java.io.ObjectInputStream(
                new java.io.ByteArrayInputStream(baos.toByteArray()))) {
            Serializable roundTripData = (Serializable) ois.readObject();
            check("com.waze.iphone".equals(CarPlayPresetHandler.extractBundleId(roundTripData)),
                "Deserialized preset data mismatch");
        }

        /* DefinitionRequest & ExecuteRequest handler contracts. */
        CarPlayPresetHandler handler = CarPlayPresetHandler.getInstance();
        CarPlayPresetHandler.setPickerEntries(p1.apps);
        CapturingPM cap = new CapturingPM();
        IPresetManager pm = cap.proxy();
        DefinitionRequest defOk = new DefinitionRequest(
            pm, Preset.TYPE_LIST, CarPlayPresetHandler.MODEL_APPLINKS_PICKER, 0, 0, null);
        handler.requestDefinition(defOk);
        check(cap.defResult == DefinitionRequest.RESULT_OK, "requestDefinition RESULT_OK");
        check(cap.defExecType == CarPlayPresetHandler.EXECUTION_TYPE_CARPLAY, "requestDefinition execType=8");
        check("Waze".equals(cap.defPreview.getMainLabel()), "definition preview main label");
        check("CarPlay".equals(cap.defPreview.getSubLabel()), "definition preview sub label");

        DefinitionRequest defOob = new DefinitionRequest(
            pm, Preset.TYPE_LIST, CarPlayPresetHandler.MODEL_APPLINKS_PICKER, 999, 0, null);
        handler.requestDefinition(defOob);
        check(cap.defResult == DefinitionRequest.RESULT_NOT_POSSIBLE, "out-of-bounds row must fail cleanly");

        ExecuteRequest execReq = new ExecuteRequest(pm, carplayPreset);
        handler.requestExecute(execReq);
        check(cap.execResult == ExecuteRequest.RESULT_ERROR,
            "requestExecute when CarPlay inactive must return RESULT_ERROR");

        /* C2.5: Verify PresetPatch patched PresetManager (direct fallback) & PresetManagerNAR (NAR guards). */
        Class<?> pmCls = Class.forName(
            "de.eso.widgets.preset.PresetManager", false, AppLinksPresetTest.class.getClassLoader());
        try (java.io.InputStream pmIn = pmCls.getResourceAsStream("/de/eso/widgets/preset/PresetManager.class")) {
            check(pmIn != null, "PresetManager.class resource missing");
            java.io.ByteArrayOutputStream pmBytes = new java.io.ByteArrayOutputStream();
            byte[] buf = new byte[4096];
            int r;
            while ((r = pmIn.read(buf)) > 0) pmBytes.write(buf, 0, r);
            String cp = new String(pmBytes.toByteArray(), StandardCharsets.ISO_8859_1);
            check(cp.contains("resolveExecutionHandler"),
                "PresetManager must carry CarPlayPresetHandler.resolveExecutionHandler fallback");
            check(cp.contains("resolveDefinitionHandler"),
                "PresetManager must carry CarPlayPresetHandler.resolveDefinitionHandler fallback");
        }
        check(CarPlayPresetHandler.resolveExecutionHandler(null, CarPlayPresetHandler.EXECUTION_TYPE_CARPLAY)
            == CarPlayPresetHandler.getInstance(),
            "resolveExecutionHandler must fall back to CarPlayPresetHandler for execType=8");
        check(CarPlayPresetHandler.resolveExecutionHandler(null, Preset.EXECUTION_TYPE_RADIO) == null,
            "resolveExecutionHandler must not hijack non-CarPlay execTypes");
        check(CarPlayPresetHandler.resolveDefinitionHandler(null, CarPlayPresetHandler.MODEL_APPLINKS_PICKER)
            == CarPlayPresetHandler.getInstance(),
            "resolveDefinitionHandler must fall back to CarPlayPresetHandler for MODEL_APPLINKS_PICKER");
        check(CarPlayPresetHandler.resolveDefinitionHandler(null, 12345) == null,
            "resolveDefinitionHandler must not hijack unrelated modelIds");

        Class<?> narCls = Class.forName(
            "de.eso.widgets.preset.PresetManagerNAR", false, AppLinksPresetTest.class.getClassLoader());
        check(narCls.getDeclaredMethod("responseDefineEvent",
            DefinitionRequest.class, int.class, Serializable.class, PresetListRow.class, int.class) != null,
            "PresetManagerNAR.responseDefineEvent must exist");
        check(narCls.getDeclaredMethod("saveToPersistence", int.class) != null,
            "PresetManagerNAR.saveToPersistence must exist");
        check(narCls.getDeclaredMethod("favoriteDefinitionChanged",
            DefinitionRequest.class, int.class, Serializable.class, PresetListRow.class, int.class) != null,
            "PresetManagerNAR.favoriteDefinitionChanged must exist");
        Class<?> narRunCls = Class.forName(
            "de.eso.widgets.preset.PresetManagerNAR$1", false, AppLinksPresetTest.class.getClassLoader());
        try (java.io.InputStream narRunIn = narRunCls.getResourceAsStream("/de/eso/widgets/preset/PresetManagerNAR$1.class")) {
            check(narRunIn != null, "PresetManagerNAR$1.class resource missing");
            java.io.ByteArrayOutputStream narRunBytes = new java.io.ByteArrayOutputStream();
            byte[] buf = new byte[4096];
            int r;
            while ((r = narRunIn.read(buf)) > 0) narRunBytes.write(buf, 0, r);
            String cp = new String(narRunBytes.toByteArray(), StandardCharsets.ISO_8859_1);
            check(cp.contains("shouldBlockExternalPresetOverwrite"),
                "PresetManagerNAR$1 must carry shouldBlockExternalPresetOverwrite guard in run()");
        }

        /* End-to-end persistence round-trip + PresetManager.handleExecution fallback with empty OSGi registry
         * AND live PresetManagerNAR.favoriteDefinitionChanged -> PresetManagerNAR$1.run() overwrite guard. */
        final java.util.Map<String, byte[]> fakeNv = new java.util.HashMap<String, byte[]>();
        de.audi.atip.storage.IStorageAccess fakeStorage = (de.audi.atip.storage.IStorageAccess) Proxy.newProxyInstance(
            de.audi.atip.storage.IStorageAccess.class.getClassLoader(),
            new Class<?>[]{ de.audi.atip.storage.IStorageAccess.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method m, Object[] a) {
                    if ("setByteArray".equals(m.getName())) {
                        fakeNv.put(a[0] + ":" + a[1], ((byte[]) a[2]).clone());
                    } else if ("getByteArray".equals(m.getName())) {
                        byte[] v = fakeNv.get(a[0] + ":" + a[1]);
                        return v != null ? v.clone() : a[2];
                    }
                    return null;
                }
            });
        java.lang.reflect.Constructor<de.audi.atip.log.NullLogChannel> nlcCtor =
            de.audi.atip.log.NullLogChannel.class.getDeclaredConstructor();
        nlcCtor.setAccessible(true);
        final de.audi.atip.log.NullLogChannel nlc = nlcCtor.newInstance();
        de.audi.atip.base.IFrameworkAccess fakeFw = (de.audi.atip.base.IFrameworkAccess) Proxy.newProxyInstance(
            de.audi.atip.base.IFrameworkAccess.class.getClassLoader(),
            new Class<?>[]{ de.audi.atip.base.IFrameworkAccess.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method m, Object[] a) {
                    if ("getStorageMgr".equals(m.getName())) return fakeStorage;
                    if ("getLogChannel".equals(m.getName())) return nlc;
                    return null;
                }
            });
        final java.util.List<Runnable> postedEvents = new java.util.ArrayList<Runnable>();
        final de.audi.atip.hmi.event.EventDispatcher fakeDisp = (de.audi.atip.hmi.event.EventDispatcher) Proxy.newProxyInstance(
            de.audi.atip.hmi.event.EventDispatcher.class.getClassLoader(),
            new Class<?>[]{ de.audi.atip.hmi.event.EventDispatcher.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method m, Object[] a) throws Exception {
                    if ("isDispatchThread".equals(m.getName())) return Boolean.TRUE;
                    if ("postEvent".equals(m.getName()) && a != null && a.length > 0
                            && a[0] instanceof de.audi.atip.hmi.event.RunnableEvent) {
                        postedEvents.add(((de.audi.atip.hmi.event.RunnableEvent) a[0]).getRunnable());
                    }
                    return null;
                }
            });
        de.audi.atip.base.IFrameworkAccess prevWidgetFw = de.esolutions.hmi.widgets.audi.base.AbstractWidget.framework;
        de.audi.tghu.hmi.evo.IHMIServiceEvo prevHmiSvc = de.esolutions.hmi.widgets.audi.base.AbstractWidget.hmiService;
        try {
            de.esolutions.hmi.widgets.audi.base.AbstractWidget.framework = fakeFw;
            de.esolutions.hmi.widgets.audi.base.AbstractWidget.hmiService = (de.audi.tghu.hmi.evo.IHMIServiceEvo) Proxy.newProxyInstance(
                de.audi.tghu.hmi.evo.IHMIServiceEvo.class.getClassLoader(),
                new Class<?>[]{ de.audi.tghu.hmi.evo.IHMIServiceEvo.class },
                new InvocationHandler() {
                    public Object invoke(Object proxy, Method m, Object[] a) {
                        if ("getEventDispatcher".equals(m.getName())) return fakeDisp;
                        return null;
                    }
                });
            org.osgi.framework.BundleContext emptyBc = (org.osgi.framework.BundleContext) Proxy.newProxyInstance(
                org.osgi.framework.BundleContext.class.getClassLoader(),
                new Class<?>[]{ org.osgi.framework.BundleContext.class },
                new InvocationHandler() {
                    public Object invoke(Object proxy, Method m, Object[] a) { return null; }
                });
            de.eso.widgets.preset.PresetManager pmBoot1 = new de.eso.widgets.preset.PresetManager(null, emptyBc, fakeFw);
            de.eso.widgets.preset.PresetPopupData ppd1 = new de.eso.widgets.preset.PresetPopupData(
                0, -1, carplayPreset, null, null, 0, null);
            ppd1.setLayoutType(0);
            pmBoot1.getPresetStorageProvider().setPresetPopupDataToStore(0, ppd1);
            pmBoot1.getPresetStorageProvider().saveToPersistence(0);

            /* Simulated reboot: fresh PresetManager with ZERO OSGi execution handlers registered. */
            de.eso.widgets.preset.PresetManager pmBoot2 = new de.eso.widgets.preset.PresetManager(null, emptyBc, fakeFw);
            de.audi.tghu.hmi.evo.IPresetPopupData reloadedPpd = pmBoot2.getPresetStorageProvider().getPersistedPresetPopupData(0);
            check(reloadedPpd != null && CarPlayPresetHandler.isCarPlayPreset(reloadedPpd.getPreset()),
                "CarPlay preset must survive PresetStorageProvider serialize/deserialize");
            /* Patched PresetManager.handleExecution must fall back to CarPlayPresetHandler and return true (not NoAppRegistered). */
            Method handleExec = de.eso.widgets.preset.PresetManager.class.getDeclaredMethod("handleExecution", int.class);
            handleExec.setAccessible(true);
            boolean execHandled = ((Boolean) handleExec.invoke(pmBoot2, new Object[]{ Integer.valueOf(0) })).booleanValue();
            check(execHandled, "handleExecution must return true via direct fallback even when OSGi registry is empty");

            /* Live PresetManagerNAR.favoriteDefinitionChanged -> PresetManagerNAR$1.run() guard test:
             * Radio overwrite of slot 0 (CarPlay) must be blocked on HMI thread, while slot 1 (empty) succeeds. */
            de.eso.widgets.preset.PresetManagerNAR pmNar = new de.eso.widgets.preset.PresetManagerNAR(null, emptyBc, fakeFw);
            PresetListRow fmRow = new PresetListRow();
            fmRow.setMainLabel("FM 101.1");
            fmRow.setSubLabel("FM");
            DefinitionRequest radioSlot0 = new DefinitionRequest(pmNar, Preset.TYPE_LIST, -1, 0, 0, null);
            radioSlot0.setPresetIndex(0);
            pmNar.favoriteDefinitionChanged(radioSlot0, DefinitionRequest.RESULT_OK, Integer.valueOf(0), fmRow, Preset.EXECUTION_TYPE_RADIO);
            DefinitionRequest clearSlot0 = new DefinitionRequest(pmNar, Preset.TYPE_LIST, -1, 0, 0, null);
            clearSlot0.setPresetIndex(0);
            pmNar.favoriteDefinitionChanged(clearSlot0, DefinitionRequest.RESULT_NOT_POSSIBLE, null, null, Preset.EXECUTION_TYPE_UNDEFINED);
            DefinitionRequest radioSlot1 = new DefinitionRequest(pmNar, Preset.TYPE_LIST, -1, 0, 0, null);
            radioSlot1.setPresetIndex(1);
            pmNar.favoriteDefinitionChanged(radioSlot1, DefinitionRequest.RESULT_OK, Integer.valueOf(1), fmRow, Preset.EXECUTION_TYPE_RADIO);
            check(postedEvents.size() == 3, "Expected 3 posted NAR RunnableEvents, got " + postedEvents.size());
            for (Runnable r : postedEvents) r.run();
            Preset afterSlot0 = pmNar.getPresetStorageProvider().getPersistedPresetPopupData(0).getPreset();
            Preset afterSlot1 = pmNar.getPresetStorageProvider().getPersistedPresetPopupData(1).getPreset();
            check(CarPlayPresetHandler.isCarPlayPreset(afterSlot0)
                && "com.waze.iphone".equals(CarPlayPresetHandler.extractBundleId(afterSlot0.getData())),
                "NAR favoriteDefinitionChanged must NOT overwrite CarPlay slot 0");
            check(afterSlot1.getExecutionType() == Preset.EXECUTION_TYPE_RADIO
                && "FM 101.1".equals(afterSlot1.getPreview().getMainLabel()),
                "NAR favoriteDefinitionChanged must still update non-CarPlay slot 1");
        } finally {
            de.esolutions.hmi.widgets.audi.base.AbstractWidget.framework = prevWidgetFw;
            de.esolutions.hmi.widgets.audi.base.AbstractWidget.hmiService = prevHmiSvc;
        }

        /* OSGi boot -> shutdown -> boot cycle must re-register cleanly. */
        final int[] regCount = new int[]{ 0 };
        final int[] unregCount = new int[]{ 0 };
        final org.osgi.framework.ServiceRegistration fakeReg = (org.osgi.framework.ServiceRegistration) Proxy.newProxyInstance(
            org.osgi.framework.ServiceRegistration.class.getClassLoader(),
            new Class<?>[]{ org.osgi.framework.ServiceRegistration.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method m, Object[] a) {
                    if ("unregister".equals(m.getName())) unregCount[0]++;
                    return null;
                }
            });
        final org.osgi.framework.BundleContext regBc = (org.osgi.framework.BundleContext) Proxy.newProxyInstance(
            org.osgi.framework.BundleContext.class.getClassLoader(),
            new Class<?>[]{ org.osgi.framework.BundleContext.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method m, Object[] a) {
                    if ("registerService".equals(m.getName())) { regCount[0]++; return fakeReg; }
                    return null;
                }
            });
        de.audi.atip.base.IFrameworkAccess bootFw = (de.audi.atip.base.IFrameworkAccess) Proxy.newProxyInstance(
            de.audi.atip.base.IFrameworkAccess.class.getClassLoader(),
            new Class<?>[]{ de.audi.atip.base.IFrameworkAccess.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method m, Object[] a) {
                    if ("getBundleCxt".equals(m.getName())) return regBc;
                    return null;
                }
            });
        CarPlayPresetHandler.shutdown();
        CarPlayPresetHandler.boot(bootFw);
        check(regCount[0] == 2, "First boot must register exec + def handlers (got " + regCount[0] + ")");
        CarPlayPresetHandler.shutdown();
        check(unregCount[0] == 2, "shutdown must unregister both handlers (got " + unregCount[0] + ")");
        CarPlayPresetHandler.boot(bootFw);
        check(regCount[0] == 4, "Second boot after shutdown must re-register both handlers (got " + regCount[0] + ")");
        CarPlayPresetHandler.shutdown();

        /* H2.3: ConsoleKeyCarPlay.openUrl skips CarPlayDisclaimerSkip when CarPlay already owns screen. */
        final String[] openedUrl = new String[]{ null };
        com.luka.carplay.input.ConsoleKeyCarPlay.setUrlRequester(new com.luka.carplay.input.ConsoleKeyCarPlay.UrlRequester() {
            public void open(String url) { openedUrl[0] = url; }
        });
        com.luka.carplay.input.ConsoleKeyCarPlay.setScreenChecker(new com.luka.carplay.input.ConsoleKeyCarPlay.ScreenChecker() {
            public boolean isCarPlayOnScreen() { return true; }
        });
        check(com.luka.carplay.input.ConsoleKeyCarPlay.openUrl("app:com.waze.iphone", null),
            "openUrl should dispatch when UrlRequester set");
        check("app:com.waze.iphone".equals(openedUrl[0]), "openUrl passed wrong URL");

        final int[] screenResetCount = new int[]{ 0 };
        com.luka.carplay.input.ConsoleKeyCarPlay.setScreenResetter(new com.luka.carplay.input.ConsoleKeyCarPlay.ScreenResetter() {
            public void reset() { screenResetCount[0]++; }
        });
        com.luka.carplay.input.ConsoleKeyCarPlay.resetScreenOwnership();
        check(screenResetCount[0] == 1, "resetScreenOwnership must invoke registered ScreenResetter");
        com.luka.carplay.input.ConsoleKeyCarPlay.setScreenResetter(null);

        System.out.println("AppLinksPresetTest PASS");
    }
}
