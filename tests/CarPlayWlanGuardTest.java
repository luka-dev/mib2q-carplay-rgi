import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.connectivity.CarPlayWlanGuard;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.HMIService;
import de.audi.atip.hmi.model.AbstractModelBank;
import de.audi.atip.hmi.model.ChoiceListener;
import de.audi.atip.hmi.model.ChoiceModel;
import de.audi.atip.hmi.model.HMIModel;
import de.audi.atip.hmi.view.IPartialPopupController;
import de.audi.atip.log.LogChannel;
import de.audi.atip.log.LogChannelFactory;
import de.audi.tghu.connectivity.hmi.evohigh.ConnectivityScreenFactory;
import de.esolutions.hmi.widgets.audi.base.AbstractWidget;
import de.esolutions.hmi.widgets.audi.base.eal.IWrappedFont;
import de.esolutions.hmi.widgets.audi.evo.widgets.PartialPopupController;
import java.io.File;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Dictionary;
import java.util.List;
import org.dsi.ifc.base.DSIListener;
import org.dsi.ifc.networking.DSIWLAN;
import org.dsi.ifc.networking.DSIWLANListener;
import org.dsi.ifc.networking.Profile;
import org.osgi.framework.BundleContext;
import org.osgi.framework.ServiceReference;
import org.osgi.framework.ServiceRegistration;
import sun.misc.Unsafe;

/** Host verification of CarPlayWlanGuard, locked WLAN ChoiceModels (2500229 / 2500020),
 *  and custom unbound partial popups (2509980 / 2509981) against real stock jars. */
public final class CarPlayWlanGuardTest {
    static final List<String> dsiCalls = new ArrayList<String>();
    static final List<Profile> sentProfiles = new ArrayList<Profile>();
    static final List<Integer> shownPopups = new ArrayList<Integer>();
    static final List<String> listenerEvents = new ArrayList<String>();
    static int[] lastSubscribedAttrs;
    static DSIListener lastNotifListener;
    static boolean throwOnSetRf;
    static boolean throwOnSetNotif;
    static long clock = 100000L;

    static final LogChannel LOG = new LogChannel() {
        public void log(int a, String b, Object c, Object d, Object e, Object f,
                        long g, long h, long i, int j, Throwable k) {}
        public void log(int a, int b, Object c, Object d, Object e, Object f,
                        long g, long h, long i, int j, Throwable k) {}
    };

    static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    static Field field(Class<?> c, String name) throws Exception {
        while (c != null) {
            try {
                Field f = c.getDeclaredField(name);
                f.setAccessible(true);
                return f;
            } catch (NoSuchFieldException e) {
                c = c.getSuperclass();
            }
        }
        throw new NoSuchFieldException(name);
    }

    static void put(Class<?> c, Object target, String name, Object value) throws Exception {
        field(c, name).set(target, value);
    }

    static Object get(Class<?> c, Object target, String name) throws Exception {
        return field(c, name).get(target);
    }

    @SuppressWarnings("unchecked")
    static <T> T proxy(Class<T> iface, InvocationHandler h) {
        return (T) Proxy.newProxyInstance(iface.getClassLoader(), new Class[]{ iface }, h);
    }

    static DSIWLAN mockWlan() {
        return proxy(DSIWLAN.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                String n = m.getName();
                if ("setNotification".equals(n)) {
                    if (throwOnSetNotif) throw new RuntimeException("boom-notif");
                    if (a != null && a.length >= 2 && a[0] instanceof int[]) {
                        lastSubscribedAttrs = (int[]) a[0];
                        lastNotifListener = (DSIListener) a[1];
                    }
                    dsiCalls.add("sub");
                } else if ("clearNotification".equals(n)) {
                    dsiCalls.add("unsub");
                } else if ("setRole".equals(n)) {
                    dsiCalls.add("setRole:" + a[0]);
                } else if ("setRFActive".equals(n)) {
                    if (throwOnSetRf) throw new RuntimeException("boom-rf");
                    dsiCalls.add("setRF:" + a[0]);
                } else if ("setProfile".equals(n)) {
                    Profile prof = (Profile) a[0];
                    sentProfiles.add(prof);
                    dsiCalls.add("setProfile:" + prof.sSIDBroadcast + ":" + prof.sSID);
                }
                return null;
            }
        });
    }

    static DSIWLANListener attach(DSIWLAN dsi) throws Exception {
        Method m = CarPlayWlanGuard.class.getDeclaredMethod("attachForTest", DSIWLAN.class);
        m.setAccessible(true);
        return (DSIWLANListener) m.invoke(null, dsi);
    }

    static void detach(DSIWLAN dsi) throws Exception {
        Method m = CarPlayWlanGuard.class.getDeclaredMethod("detachForTest", DSIWLAN.class);
        m.setAccessible(true);
        m.invoke(null, dsi);
    }

    static boolean hasPendingRetry() throws Exception {
        Method m = CarPlayWlanGuard.class.getDeclaredMethod("hasPendingRetryForTest");
        m.setAccessible(true);
        return ((Boolean) m.invoke(null)).booleanValue();
    }

    static void setWirelessEnabled(boolean on) throws Exception {
        put(CarPlaySettingsUi.class, null, "currentWirelessCarPlay", Integer.valueOf(on ? 1 : 0));
        put(CarPlaySettingsUi.class, null, "wirelessCarPlayLoaded", Boolean.TRUE);
    }

    static void setStandby(boolean on) throws Exception {
        put(CarPlaySettingsUi.class, null, "currentStandby", Integer.valueOf(on ? 1 : 0));
    }

    static void setWifiInternetEnabled(boolean on) throws Exception {
        put(CarPlaySettingsUi.class, null, "currentWifiInternet", Integer.valueOf(on ? 1 : 0));
    }

    static Unsafe unsafe() throws Exception {
        Field f = Unsafe.class.getDeclaredField("theUnsafe");
        f.setAccessible(true);
        return (Unsafe) f.get(null);
    }

    static Profile makeProfile(boolean broadcast, String ssid, String key, int cryptoModel, int authModel) {
        String[] keys = new String[]{ key, "", "", "" };
        return new Profile(7, "Default WLAN Name", keys, (short) 0, broadcast, ssid, cryptoModel, authModel, true, 11);
    }

    static Profile makeProfile(boolean broadcast, String ssid, String key, int authModel) {
        return makeProfile(broadcast, ssid, key, DSIWLAN.CRYPTOMODELS_CM_WPA2_AES_CCMP, authModel);
    }

    static void reset(int installedState) throws Exception {
        dsiCalls.clear();
        sentProfiles.clear();
        shownPopups.clear();
        listenerEvents.clear();
        lastSubscribedAttrs = null;
        lastNotifListener = null;
        throwOnSetRf = false;
        throwOnSetNotif = false;
        clock = 100000L;
        setStandby(false);
        setWirelessEnabled(true);
        setWifiInternetEnabled(false);
        CarPlayWlanGuard.configureForTest(installedState, null, null, clock, true);
    }

    static void advance(long deltaMs) {
        clock += deltaMs;
        CarPlayWlanGuard.setClockForTest(clock);
    }

    static void advanceAndEval(long deltaMs) {
        advance(deltaMs);
        CarPlayWlanGuard.evaluateNow();
    }

    static void sendReadyEnabled(DSIWLANListener l) {
        l.updateWlanEnabled(true, 1);
        l.updateStartupState(DSIWLAN.STARTUPSTATES_SUS_READY, 1);
    }

    public static void main(String[] args) throws Exception {
        final boolean[] directPpPopupCalled = new boolean[1];
        final List<de.audi.atip.hmi.event.RunnableEvent> edtQueue = new ArrayList<de.audi.atip.hmi.event.RunnableEvent>();
        final boolean[] onEdt = new boolean[]{ false };
        final boolean[] dispatcherPresent = new boolean[]{ true };
        final de.audi.atip.hmi.event.EventDispatcher edt = proxy(
            de.audi.atip.hmi.event.EventDispatcher.class, new InvocationHandler() {
                public Object invoke(Object p, Method m, Object[] a) {
                    if ("isDispatchThread".equals(m.getName())) return Boolean.valueOf(onEdt[0]);
                    if ("postEvent".equals(m.getName()) && a != null && a.length > 0
                            && a[0] instanceof de.audi.atip.hmi.event.RunnableEvent) {
                        edtQueue.add((de.audi.atip.hmi.event.RunnableEvent) a[0]);
                        return null;
                    }
                    if (m.getReturnType() == boolean.class) return Boolean.FALSE;
                    if (m.getReturnType() == int.class) return Integer.valueOf(0);
                    return null;
                }
            });
        final Runnable drainEdt = new Runnable() {
            public void run() {
                boolean prev = onEdt[0];
                onEdt[0] = true;
                try {
                    while (!edtQueue.isEmpty()) {
                        edtQueue.remove(0).dispatch();
                    }
                } finally {
                    onEdt[0] = prev;
                }
            }
        };
        final HMIService hmi = proxy(HMIService.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                if ("getEventDispatcher".equals(m.getName())) {
                    return dispatcherPresent[0] ? edt : null;
                }
                if ("getPopupManager".equals(m.getName())) {
                    directPpPopupCalled[0] = true;
                    return null;
                }
                if ("showPartialPopup".equals(m.getName())) {
                    shownPopups.add((Integer) a[1]);
                    return null;
                }
                return null;
            }
        });
        final BundleContext[] activeBc = new BundleContext[1];
        final IFrameworkAccess fw = proxy(IFrameworkAccess.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                if ("getLogChannel".equals(m.getName())) return LOG;
                if ("getHMIService".equals(m.getName())) return hmi;
                if ("getBundleCxt".equals(m.getName())) return activeBc[0];
                if ("getLanguageMgr".equals(m.getName())) {
                    return proxy(de.audi.atip.i18n.ILanguageManager.class, new InvocationHandler() {
                        public Object invoke(Object x, Method xm, Object[] xa) {
                            return new de.audi.atip.i18n.Language(-1, "en_US", "en", "English", 0, java.util.Locale.US);
                        }
                    });
                }
                if (m.getReturnType() == int.class) return Integer.valueOf(1);
                if (m.getReturnType() == boolean.class) return Boolean.FALSE;
                return null;
            }
        });
        AbstractWidget.setFrameworkAccess(fw);
        AbstractModelBank.initLogging(proxy(LogChannelFactory.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) { return LOG; }
        }));
        IWrappedFont[][] fonts = new IWrappedFont[7][];
        for (int i = 0; i < fonts.length; i++) fonts[i] = new IWrappedFont[0];
        put(Class.forName("de.audi.tghu.connectivity.hmi.evohigh.FontFactory"), null, "fontArrays", fonts);

        // 0. Pre-boot (wirelessCarPlayLoaded == false): lock inactive, no DSI commands, OFF passes through.
        reset(1);
        put(CarPlaySettingsUi.class, null, "wirelessCarPlayLoaded", Boolean.FALSE);
        check(!CarPlayWlanGuard.isWlanLockActive(), "pre-boot must not lock WLAN before setting is loaded");
        DSIWLAN dsi = mockWlan();
        DSIWLANListener l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_CLIENT, 1);
        advanceAndEval(CarPlayWlanGuard.SETTLE_DELAY_MS + 1L);
        check(dsiCalls.isEmpty(), "pre-boot must emit no DSI commands: " + dsiCalls);
        put(CarPlaySettingsUi.class, null, "fw", fw);

        // 1. Wired-only install (filesystem absent): start() skips tracker, guard disabled, lock inactive.
        reset(-1);
        File tmpDir = File.createTempFile("cp-wlan-test", "");
        tmpDir.delete();
        tmpDir.mkdirs();
        tmpDir.deleteOnExit();
        File daemonFile = new File(tmpDir, "wireless-daemon");
        File readyFile = new File(tmpDir, "carplay_wireless_ready");
        daemonFile.deleteOnExit();
        readyFile.deleteOnExit();
        CarPlayWlanGuard.configureForTest(-1, daemonFile.getAbsolutePath(), readyFile.getAbsolutePath(), clock, true);
        activeBc[0] = proxy(BundleContext.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) { return null; }
        });
        CarPlayWlanGuard.start(fw);
        check(get(CarPlayWlanGuard.class, null, "tracker") == null, "wired-only start() must not open ServiceTracker");
        check(!CarPlayWlanGuard.isWirelessInstalled(), "absent files must report not installed");
        check(!CarPlayWlanGuard.isWlanLockActive(), "wired-only must not lock WLAN");
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_CLIENT, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        l.updateProfile(makeProfile(false, "AUDI", "Secret1234", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        advanceAndEval(CarPlayWlanGuard.SETTLE_DELAY_MS + 1L);
        check(dsiCalls.isEmpty(), "wired-only must emit no DSIWLAN commands: " + dsiCalls);

        // Creating wireless-daemon enables installed check even without ready file.
        check(daemonFile.createNewFile(), "create daemon marker");
        advance(CarPlayWlanGuard.INSTALLED_CACHE_MS + 1L);
        check(CarPlayWlanGuard.isWirelessInstalled(), "daemon file must report installed");
        check(CarPlayWlanGuard.isWlanLockActive(), "installed + enabled must lock WLAN");

        // 1b. OSGi DSIListener registration for responses/asyncException + stale tracker guard.
        reset(1);
        final List<String> regClasses = new ArrayList<String>();
        final List<Object> regServices = new ArrayList<Object>();
        final List<Dictionary<?, ?>> regProps = new ArrayList<Dictionary<?, ?>>();
        final int[] unregCount = new int[1];
        final DSIWLAN osgiDsi = mockWlan();
        final ServiceReference dsiRef = proxy(ServiceReference.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                if ("getProperty".equals(m.getName())) {
                    if ("DEVICE_INSTANCE".equals(a[0])) return Integer.valueOf(0);
                    return null;
                }
                if ("equals".equals(m.getName())) return Boolean.valueOf(p == a[0]);
                if ("hashCode".equals(m.getName())) return Integer.valueOf(System.identityHashCode(p));
                return null;
            }
        });
        activeBc[0] = proxy(BundleContext.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) {
                String n = m.getName();
                if ("getService".equals(n)) return (a[0] == dsiRef) ? osgiDsi : null;
                if ("ungetService".equals(n)) return Boolean.TRUE;
                if ("registerService".equals(n)) {
                    regClasses.add((String) a[0]);
                    regServices.add(a[1]);
                    regProps.add((Dictionary<?, ?>) a[2]);
                    return proxy(ServiceRegistration.class, new InvocationHandler() {
                        public Object invoke(Object rp, Method rm, Object[] ra) {
                            if ("unregister".equals(rm.getName())) unregCount[0]++;
                            return null;
                        }
                    });
                }
                return null;
            }
        });
        CarPlayWlanGuard.start(fw);
        Object tracker1 = get(CarPlayWlanGuard.class, null, "tracker");
        check(tracker1 != null, "installed start() must open ServiceTracker");
        org.osgi.util.tracker.ServiceTrackerCustomizer cust1 =
            (org.osgi.util.tracker.ServiceTrackerCustomizer) get(tracker1.getClass(), tracker1, "customizer");
        cust1.addingService(dsiRef);
        check(regClasses.equals(Arrays.asList(DSIListener.class.getName())),
            "must register OSGi DSIListener: " + regClasses);
        check(regServices.get(0) instanceof DSIWLANListener, "registered service must be DSIWLANListener");
        check(DSIWLANListener.class.getName().equals(regProps.get(0).get("DEVICE_NAME")), "DEVICE_NAME mismatch");
        check(Integer.valueOf(0).equals(regProps.get(0).get("DEVICE_INSTANCE")), "DEVICE_INSTANCE mismatch");
        check(lastSubscribedAttrs != null && lastSubscribedAttrs.length == 5
            && lastSubscribedAttrs[0] == DSIWLAN.ATTR_WLANENABLED
            && lastSubscribedAttrs[1] == DSIWLAN.ATTR_STARTUPSTATE,
            "WATCHED_ATTRS must subscribe to WLANENABLED and STARTUPSTATE first");
        DSIWLANListener notifL = (DSIWLANListener) lastNotifListener;
        DSIWLANListener respL = (DSIWLANListener) regServices.get(0);
        check(notifL != null && respL != null, "both notification and response listeners present");

        // Stop -> restart; deferred removedService from tracker1 must NOT detach tracker2's DSI.
        CarPlayWlanGuard.stop();
        check(unregCount[0] == 1, "stop() must unregister OSGi DSIListener, got " + unregCount[0]);
        CarPlayWlanGuard.start(fw);
        Object tracker2 = get(CarPlayWlanGuard.class, null, "tracker");
        org.osgi.util.tracker.ServiceTrackerCustomizer cust2 =
            (org.osgi.util.tracker.ServiceTrackerCustomizer) get(tracker2.getClass(), tracker2, "customizer");
        cust2.addingService(dsiRef);
        check(get(CarPlayWlanGuard.class, null, "activeDsi") == osgiDsi, "tracker2 attached");
        cust1.removedService(dsiRef, osgiDsi);
        check(get(CarPlayWlanGuard.class, null, "activeDsi") == osgiDsi && unregCount[0] == 1,
            "stale tracker1 removedService must not detach tracker2");
        CarPlayWlanGuard.stop();
        check(unregCount[0] == 2, "second stop() must unregister tracker2 listener");

        // Throwing setNotification must also unregister the just-registered OSGi DSIListener.
        reset(1);
        unregCount[0] = 0;
        regClasses.clear();
        throwOnSetNotif = true;
        CarPlayWlanGuard.start(fw);
        Object tracker3 = get(CarPlayWlanGuard.class, null, "tracker");
        org.osgi.util.tracker.ServiceTrackerCustomizer cust3 =
            (org.osgi.util.tracker.ServiceTrackerCustomizer) get(tracker3.getClass(), tracker3, "customizer");
        cust3.addingService(dsiRef);
        throwOnSetNotif = false;
        check(regClasses.size() == 1 && unregCount[0] == 1,
            "failed setNotification must unregister OSGi DSIListener");
        CarPlayWlanGuard.stop();
        activeBc[0] = null;

        // 2. Wireless disabled in settings: no DSI commands, no lock.
        reset(1);
        setWirelessEnabled(false);
        check(!CarPlayWlanGuard.isWlanLockActive(), "disabled setting must not lock WLAN");
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_CLIENT, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        l.updateProfile(makeProfile(false, "AUDI", "Secret1234", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        advanceAndEval(CarPlayWlanGuard.SETTLE_DELAY_MS + 1L);
        check(dsiCalls.isEmpty(), "disabled setting must emit no DSIWLAN commands: " + dsiCalls);

        // 2b. Initial snapshot grace prevents premature commands before wlanEnabled/startupState arrive.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        l.updateRole(DSIWLAN.ROLES_ROLE_CLIENT, 1);
        check(dsiCalls.isEmpty(), "must wait during initial snapshot grace");
        check(hasPendingRetry(), "grace wait must schedule retry");
        advance(50L);
        l.updateWlanEnabled(false, 1);
        check(!hasPendingRetry(), "wlanEnabled=false must cancel grace retry");
        advanceAndEval(CarPlayWlanGuard.INITIAL_SNAPSHOT_GRACE_MS + CarPlayWlanGuard.SETTLE_DELAY_MS);
        check(dsiCalls.isEmpty(), "no premature command when wlanEnabled=false arrived in grace");

        // If wlanEnabled/startupState are never emitted, guard still proceeds after grace + settle.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        l.updateRole(DSIWLAN.ROLES_ROLE_CLIENT, 1);
        advanceAndEval(CarPlayWlanGuard.INITIAL_SNAPSHOT_GRACE_MS - 1L);
        check(dsiCalls.isEmpty(), "still within grace/settle");
        advanceAndEval(CarPlayWlanGuard.SETTLE_DELAY_MS + 1L);
        check(dsiCalls.equals(Arrays.asList("setRole:1")), "must proceed after grace/settle if attrs omitted: " + dsiCalls);

        // 2c. Settle debounce waits once on change and is not starved by duplicate identical updates.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_CLIENT, 1);
        check(dsiCalls.isEmpty() && hasPendingRetry(), "must wait SETTLE_DELAY_MS on new unsatisfied role");
        advance(800L);
        l.updateRole(DSIWLAN.ROLES_ROLE_CLIENT, 1); // duplicate unchanged
        check(dsiCalls.isEmpty(), "still 200 ms left in settle window");
        advanceAndEval(200L);
        check(dsiCalls.equals(Arrays.asList("setRole:1")), "duplicate update must not starve settle: " + dsiCalls);

        // 3. Ordered enforcement: Role -> RF -> Profile (defensive copy, all fields preserved).
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_CLIENT, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        Profile orig = makeProfile(false, "AUDI_MMI", "PassWord99!",
            DSIWLAN.CRYPTOMODELS_CM_WPA2_AES_CCMP, DSIWLAN.AUTHENTICATIONMODELS_AM_NONE);
        l.updateProfile(orig, 1);
        advanceAndEval(CarPlayWlanGuard.SETTLE_DELAY_MS);
        check(dsiCalls.equals(Arrays.asList("setRole:1")), "expected setRole:1, got " + dsiCalls);
        check(hasPendingRetry(), "dispatch must schedule watchdog retry");

        orig.keys[0] = "MUTATED_AFTER_CALLBACK";
        l.responseSetRole(DSIWLAN.RESULT_RESULT_OK);
        check(hasPendingRetry(), "silent OK without update* must keep retry scheduled");
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        check(dsiCalls.equals(Arrays.asList("setRole:1")) && hasPendingRetry(),
            "RF_OFF must wait remaining RF_OFF_SETTLE_DELAY_MS before setRF: " + dsiCalls);
        advanceAndEval(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS - CarPlayWlanGuard.SETTLE_DELAY_MS);
        check(dsiCalls.equals(Arrays.asList("setRole:1", "setRF:true")), "expected setRF:true, got " + dsiCalls);

        l.responseSetRFActive(DSIWLAN.RESULT_RESULT_OK);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_ON, 1);
        check(dsiCalls.equals(Arrays.asList("setRole:1", "setRF:true", "setProfile:true:AUDI_MMI")),
            "expected setProfile, got " + dsiCalls);
        check(sentProfiles.size() == 1, "expected 1 sent profile");
        Profile sent = sentProfiles.get(0);
        check(sent.identifier == 7 && "Default WLAN Name".equals(sent.name), "id/name preserved");
        check(sent.keys != null && sent.keys.length == 4 && "PassWord99!".equals(sent.keys[0]), "key preserved");
        check(sent.keyNumber == 0 && sent.sSIDBroadcast && "AUDI_MMI".equals(sent.sSID), "ssid/broadcast preserved");
        check(sent.cryptoModel == DSIWLAN.CRYPTOMODELS_CM_WPA2_AES_CCMP
            && sent.authenticationModel == DSIWLAN.AUTHENTICATIONMODELS_AM_NONE
            && sent.active && sent.channel == 11, "crypto/auth/active/channel preserved");

        l.responseSetProfile(DSIWLAN.RESULT_RESULT_OK);
        l.updateProfile(makeProfile(true, "AUDI_MMI", "PassWord99!", DSIWLAN.AUTHENTICATIONMODELS_AM_NONE), 1);
        check(!hasPendingRetry(), "all satisfied must cancel retry timer");
        dsiCalls.clear();
        CarPlayWlanGuard.evaluateNow();
        check(dsiCalls.isEmpty(), "already satisfied must emit nothing: " + dsiCalls);

        // 4. ROLE_AP_CLIENT_COMBINED (4) must be preserved, not downgraded to 1.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP_CLIENT_COMBINED, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        advanceAndEval(CarPlayWlanGuard.SETTLE_DELAY_MS);
        check(dsiCalls.isEmpty() && hasPendingRetry(), "RF_OFF must still settle at 1 s: " + dsiCalls);
        advanceAndEval(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS - CarPlayWlanGuard.SETTLE_DELAY_MS);
        check(dsiCalls.equals(Arrays.asList("setRF:true")), "must keep combined role 4: " + dsiCalls);

        // 5. Booting / failed / wlanEnabled=false / non-operational RF / standby / invalid flag + gate reset.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        l.updateWlanEnabled(true, 1);
        l.updateStartupState(DSIWLAN.STARTUPSTATES_SUS_BOOTING, 1);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        advanceAndEval(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS);
        check(dsiCalls.isEmpty(), "SUS_BOOTING must pause");
        l.updateStartupState(DSIWLAN.STARTUPSTATES_SUS_FAILED, 1);
        check(dsiCalls.isEmpty() && !CarPlayWlanGuard.isWlanLockActive(),
            "SUS_FAILED must pause and disable UI lock");
        l.updateWlanEnabled(false, 1);
        l.updateStartupState(DSIWLAN.STARTUPSTATES_SUS_READY, 1);
        check(dsiCalls.isEmpty(), "wlanEnabled=false must pause");
        check(!CarPlayWlanGuard.isWlanLockActive(), "wlanEnabled=false must disable UI lock");
        l.updateWlanEnabled(true, 1);
        check(dsiCalls.equals(Arrays.asList("setRF:true")), "ready + enabled must enforce: " + dsiCalls);

        int[] blockedRf = new int[]{
            DSIWLAN.RFSTATES_RF_NOT_OPERATIONAL,
            DSIWLAN.RFSTATES_RF_NOT_OPERATIONAL_TEMPERATURE,
            DSIWLAN.RFSTATES_RF_NOT_ALLOWED
        };
        for (int i = 0; i < blockedRf.length; i++) {
            reset(1);
            l = attach(dsi);
            dsiCalls.clear();
            sendReadyEnabled(l);
            l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
            l.updateRFActive(blockedRf[i], 1);
            l.updateProfile(makeProfile(false, "AUDI", "Secret1234", DSIWLAN.AUTHENTICATIONMODELS_AM_NONE), 1);
            advanceAndEval(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS);
            check(dsiCalls.isEmpty(), "RF state " + blockedRf[i] + " must never push: " + dsiCalls);
            check(!CarPlayWlanGuard.isWlanLockActive(), "RF state " + blockedRf[i] + " must disable UI lock");
            check(!hasPendingRetry(), "RF state " + blockedRf[i] + " must cancel retry");
        }

        // Standby pauses; wake waits WAKE_GRACE_MS so ConMan can bring the AP up cleanly (#224).
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        setStandby(true);
        CarPlayWlanGuard.onPowerStandbyChanged();
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        advanceAndEval(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS);
        check(dsiCalls.isEmpty(), "standby must pause");
        setStandby(false);
        CarPlayWlanGuard.onPowerStandbyChanged();
        check(dsiCalls.isEmpty() && hasPendingRetry(), "wake must hold off during WAKE_GRACE_MS: " + dsiCalls);
        advanceAndEval(CarPlayWlanGuard.WAKE_GRACE_MS - 1L);
        check(dsiCalls.isEmpty(), "still within WAKE_GRACE_MS: " + dsiCalls);
        advanceAndEval(1L);
        check(dsiCalls.equals(Arrays.asList("setRF:true")), "wake must enforce after WAKE_GRACE_MS: " + dsiCalls);

        // If ConMan brings RF_ON during WAKE_GRACE_MS, guard emits nothing and cancels retry.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        setStandby(true);
        CarPlayWlanGuard.onPowerStandbyChanged();
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        setStandby(false);
        CarPlayWlanGuard.onPowerStandbyChanged();
        advance(3000L);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_ON, 1);
        check(dsiCalls.isEmpty() && !hasPendingRetry(), "RF_ON during wake grace must emit nothing: " + dsiCalls);

        // Ignition-off race 1: RF_OFF arrives before DSIPowerManagement standby (within 5 s settle).
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_ON, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        advanceAndEval(2000L);
        check(dsiCalls.isEmpty() && hasPendingRetry(), "RF_OFF must wait RF_OFF_SETTLE_DELAY_MS before setRF");
        setStandby(true);
        CarPlayWlanGuard.onPowerStandbyChanged();
        advanceAndEval(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS);
        check(dsiCalls.isEmpty() && !hasPendingRetry(), "standby arriving during RF_OFF settle must suppress setRF");

        // Ignition-off race 2: ClampS 1->0 holds off enforcement for CLAMP_S_OFF_SETTLE_MS,
        // and ClampS 0->1 triggers WAKE_GRACE_MS.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_ON, 1);
        CarPlayWlanGuard.onClampSChanged(1, 0);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        advanceAndEval(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS);
        check(dsiCalls.isEmpty() && hasPendingRetry(), "ClampS 1->0 must hold off past RF_OFF settle");
        advanceAndEval(CarPlayWlanGuard.CLAMP_S_OFF_SETTLE_MS - CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS - 1L);
        check(dsiCalls.isEmpty(), "still within CLAMP_S_OFF_SETTLE_MS");
        advanceAndEval(1L);
        check(dsiCalls.equals(Arrays.asList("setRF:true")),
            "if MMI stays awake past CLAMP_S_OFF_SETTLE_MS, guard recovers RF: " + dsiCalls);

        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        advance(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS);
        CarPlayWlanGuard.onClampSChanged(0, 1);
        check(dsiCalls.isEmpty() && hasPendingRetry(), "ClampS 0->1 must hold off during WAKE_GRACE_MS");
        advanceAndEval(CarPlayWlanGuard.WAKE_GRACE_MS - 1L);
        check(dsiCalls.isEmpty(), "still within ClampS wake grace");
        advanceAndEval(1L);
        check(dsiCalls.equals(Arrays.asList("setRF:true")), "ClampS 0->1 must enforce after WAKE_GRACE_MS");

        // P2 #8: Toggling Wireless CarPlay OFF -> ON during WAKE_GRACE_MS must NOT clear wake hold.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        setStandby(true);
        CarPlayWlanGuard.onPowerStandbyChanged();
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        setStandby(false);
        CarPlayWlanGuard.onPowerStandbyChanged();
        advance(1000L);
        setWirelessEnabled(false);
        CarPlayWlanGuard.onSettingsChanged();
        setWirelessEnabled(true);
        CarPlayWlanGuard.onSettingsChanged();
        check(dsiCalls.isEmpty() && hasPendingRetry(),
            "toggle OFF->ON during WAKE_GRACE_MS must keep wake hold: " + dsiCalls);
        advanceAndEval(CarPlayWlanGuard.WAKE_GRACE_MS - 1001L);
        check(dsiCalls.isEmpty(), "still within wake grace after toggle");
        advanceAndEval(1L);
        check(dsiCalls.equals(Arrays.asList("setRF:true")),
            "must enforce once WAKE_GRACE_MS elapses after toggle: " + dsiCalls);

        // P1 #2: Overlapping evaluator blocked before LOCK must observe newer clock + wake hold under LOCK.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        advance(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS);
        final Object guardLock = get(CarPlayWlanGuard.class, null, "LOCK");
        final Thread[] evalThread = new Thread[1];
        synchronized (guardLock) {
            evalThread[0] = new Thread(new Runnable() {
                public void run() { CarPlayWlanGuard.evaluateNow(); }
            });
            evalThread[0].start();
            // Let evalThread run past isWirelessInstalled() and block on LOCK.
            Thread.sleep(25L);
            advance(1L);
            // Simulate ClampS 0->1 while evalThread is blocked before LOCK.
            put(CarPlayWlanGuard.class, null, "wakeGraceSinceMs", Long.valueOf(clock));
            put(CarPlayWlanGuard.class, null, "stateRevision",
                Integer.valueOf(((Integer) get(CarPlayWlanGuard.class, null, "stateRevision")).intValue() + 1));
        }
        evalThread[0].join(2000L);
        check(!evalThread[0].isAlive(), "evalThread must finish");
        check(dsiCalls.isEmpty() && hasPendingRetry(),
            "blocked evaluator must preserve newer wake hold under LOCK: " + dsiCalls);

        // P1 #3: evaluateAndDispatch must never acquire CarPlayBtProfileGuard.LOCK on dispatch path.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        advance(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS);
        final Object btLock = get(com.luka.carplay.connectivity.CarPlayBtProfileGuard.class, null, "LOCK");
        synchronized (btLock) {
            Thread t = new Thread(new Runnable() {
                public void run() { CarPlayWlanGuard.evaluateNow(); }
            });
            t.start();
            t.join(2000L);
            check(!t.isAlive(), "evaluateAndDispatch must not block on CarPlayBtProfileGuard.LOCK");
        }
        check(dsiCalls.equals(Arrays.asList("setRF:true")), "dispatch completes without BT lock: " + dsiCalls);

        // Round 2 P1: CarPlaySettingsUi.currentStandby=1 (before onPowerStandbyChanged) blocks dispatch.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        advance(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS);
        setStandby(true); // without calling onPowerStandbyChanged yet
        CarPlayWlanGuard.evaluateNow();
        check(dsiCalls.isEmpty() && !hasPendingRetry(),
            "volatile currentStandby=1 must suppress dispatch before callback arrives: " + dsiCalls);

        // Round 2 P2: Backward clock step while WAKE_GRACE_MS is active rebases hold instead of bypassing.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        advance(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS);
        CarPlayWlanGuard.onClampSChanged(0, 1);
        advance(-1L); // backward clock step by 1 ms
        CarPlayWlanGuard.evaluateNow();
        check(dsiCalls.isEmpty() && hasPendingRetry(),
            "backward clock step must rebase active wake hold instead of dispatching: " + dsiCalls);
        advanceAndEval(CarPlayWlanGuard.WAKE_GRACE_MS - 1L);
        check(dsiCalls.isEmpty(), "still within rebased WAKE_GRACE_MS");
        advanceAndEval(1L);
        check(dsiCalls.equals(Arrays.asList("setRF:true")), "rebased WAKE_GRACE_MS expires cleanly");

        // Invalid validFlag ignored.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_CLIENT, 2);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 0);
        advanceAndEval(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS);
        check(dsiCalls.isEmpty(), "invalid validFlag must be ignored");

        // 6. Defensive profile check: never wipe empty/redacted/short passphrase or WPA2+AM_NONE without key.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_ON, 1);
        l.updateProfile(makeProfile(false, "", "Secret1234", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        l.updateProfile(makeProfile(false, "AUDI", "", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        l.updateProfile(makeProfile(false, "AUDI", null, DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        l.updateProfile(makeProfile(false, "AUDI", "short7!", DSIWLAN.AUTHENTICATIONMODELS_AM_NONE), 1);
        // Stock MHI2Q writes AM_NONE (1) for WPA2/WPA/WAPI — missing key MUST be rejected.
        Profile wpa2AmNoneNoKey = new Profile(1, "n", null, (short) 0, false, "AUDI",
            DSIWLAN.CRYPTOMODELS_CM_WPA2_AES_CCMP, DSIWLAN.AUTHENTICATIONMODELS_AM_NONE, true, 11);
        l.updateProfile(wpa2AmNoneNoKey, 1);
        // Unset cryptoModel (0) with AM_NONE MUST be rejected.
        Profile unsetCrypto = new Profile(1, "n", null, (short) 0, false, "OPEN_AP",
            0, DSIWLAN.AUTHENTICATIONMODELS_AM_NONE, true, 11);
        l.updateProfile(unsetCrypto, 1);
        // WEP128 requires >= 13 chars; WEP64 requires >= 5 chars.
        l.updateProfile(makeProfile(false, "AUDI", "123456789012",
            DSIWLAN.CRYPTOMODELS_CM_WEP128, DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        l.updateProfile(makeProfile(false, "AUDI", "1234",
            DSIWLAN.CRYPTOMODELS_CM_WEP64, DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        // Plaintext with AM_PSK rejected.
        Profile plainPsk = new Profile(1, "n", null, (short) 0, false, "OPEN_AP",
            DSIWLAN.CRYPTOMODELS_CM_PLAINTEXT, DSIWLAN.AUTHENTICATIONMODELS_AM_PSK, true, 11);
        l.updateProfile(plainPsk, 1);
        Profile badIdx = new Profile(1, "n", new String[]{"Secret1234"}, (short) 2, false, "AUDI",
            DSIWLAN.CRYPTOMODELS_CM_WPA2_AES_CCMP, DSIWLAN.AUTHENTICATIONMODELS_AM_PSK, true, 11);
        l.updateProfile(badIdx, 1);
        advanceAndEval(CarPlayWlanGuard.SETTLE_DELAY_MS);
        check(dsiCalls.isEmpty(), "unsafe profiles must be skipped: " + dsiCalls);
        // True open network: CM_PLAINTEXT (1) + AM_NONE (1) allowed.
        Profile openNet = new Profile(1, "n", null, (short) 0, false, "OPEN_AP",
            DSIWLAN.CRYPTOMODELS_CM_PLAINTEXT, DSIWLAN.AUTHENTICATIONMODELS_AM_NONE, true, 11);
        l.updateProfile(openNet, 1);
        advanceAndEval(CarPlayWlanGuard.SETTLE_DELAY_MS);
        check(dsiCalls.equals(Arrays.asList("setProfile:true:OPEN_AP")), "true open network allowed: " + dsiCalls);

        // 7. Throttling, failure cap, unsolicited stock responses, missing responses, silent OK, resets.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        // Unsolicited stock error responses while idle must NOT touch our failure cap.
        for (int i = 0; i < 5; i++) {
            l.responseSetRFActive(DSIWLAN.RESULT_ERROR_GENERAL);
            l.asyncException(DSIWLAN.RESULT_ERROR_GENERAL, "stock", DSIWLAN.RT_SETRFACTIVE);
        }
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        advanceAndEval(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS);
        check(dsiCalls.size() == 1, "unsolicited stock failures must not exhaust cap: " + dsiCalls);
        // Wrong-kind unsolicited response while RF is in-flight must also be ignored.
        l.responseSetRole(DSIWLAN.RESULT_ERROR_GENERAL);
        l.responseSetRFActive(DSIWLAN.RESULT_ERROR_GENERAL);
        advance(1000L);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        check(dsiCalls.size() == 1, "must throttle within 5 s: " + dsiCalls);
        advanceAndEval(CarPlayWlanGuard.CMD_THROTTLE_MS);
        l.asyncException(DSIWLAN.RESULT_ERROR_REQUEST_TOO_EARLY, "early", DSIWLAN.RT_SETRFACTIVE);
        advanceAndEval(CarPlayWlanGuard.CMD_THROTTLE_MS);
        l.responseSetRFActive(DSIWLAN.RESULT_ERROR_GENERAL);
        check(!hasPendingRetry(), "exhausting failure cap must cancel retry");
        advanceAndEval(CarPlayWlanGuard.CMD_THROTTLE_MS);
        check(dsiCalls.size() == 3, "must stop after 3 failures: " + dsiCalls);

        // wlanEnabled false -> true resets exhausted gate.
        l.updateWlanEnabled(false, 1);
        l.updateWlanEnabled(true, 1);
        check(dsiCalls.size() == 4, "wlanEnabled re-enable must reset gates: " + dsiCalls);

        // Exhaust again, verify startupState SUS_FAILED -> SUS_READY resets gates.
        l.responseSetRFActive(DSIWLAN.RESULT_ERROR_GENERAL);
        advanceAndEval(CarPlayWlanGuard.CMD_THROTTLE_MS);
        l.responseSetRFActive(DSIWLAN.RESULT_ERROR_GENERAL);
        advanceAndEval(CarPlayWlanGuard.CMD_THROTTLE_MS);
        l.responseSetRFActive(DSIWLAN.RESULT_ERROR_GENERAL);
        check(dsiCalls.size() == 6 && !hasPendingRetry(), "re-exhausted at 6");
        l.updateStartupState(DSIWLAN.STARTUPSTATES_SUS_FAILED, 1);
        l.updateStartupState(DSIWLAN.STARTUPSTATES_SUS_READY, 1);
        check(dsiCalls.size() == 7, "SUS_READY recovery must reset gates: " + dsiCalls);

        // Toggle wireless OFF -> ON resets gates.
        l.responseSetRFActive(DSIWLAN.RESULT_ERROR_GENERAL);
        advanceAndEval(CarPlayWlanGuard.CMD_THROTTLE_MS);
        l.responseSetRFActive(DSIWLAN.RESULT_ERROR_GENERAL);
        advanceAndEval(CarPlayWlanGuard.CMD_THROTTLE_MS);
        l.responseSetRFActive(DSIWLAN.RESULT_ERROR_GENERAL);
        setWirelessEnabled(false);
        CarPlayWlanGuard.onSettingsChanged();
        setWirelessEnabled(true);
        CarPlayWlanGuard.onSettingsChanged();
        check(dsiCalls.size() == 10, "settings re-enable must reset gates: " + dsiCalls);

        // Missing responses (no responseSet* ever delivered): watchdog retries up to attempt cap.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        advanceAndEval(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS);
        for (int i = 0; i < 8; i++) {
            if (i < CarPlayWlanGuard.MAX_ATTEMPTS_WITHOUT_CHANGE - 1) {
                check(hasPendingRetry(), "missing response attempt " + i + " must schedule watchdog");
            }
            advanceAndEval(CarPlayWlanGuard.CMD_THROTTLE_MS);
        }
        check(dsiCalls.size() == CarPlayWlanGuard.MAX_ATTEMPTS_WITHOUT_CHANGE,
            "missing responses must retry up to attempt cap: " + dsiCalls.size());
        check(!hasPendingRetry(), "attempt cap exhaustion must cancel retry");

        // Attempt cap on silent OK responses without state change.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        advanceAndEval(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS);
        for (int i = 0; i < 10; i++) {
            l.responseSetRFActive(DSIWLAN.RESULT_RESULT_OK);
            advanceAndEval(CarPlayWlanGuard.CMD_THROTTLE_MS);
        }
        check(dsiCalls.size() == CarPlayWlanGuard.MAX_ATTEMPTS_WITHOUT_CHANGE,
            "must stop after attempt cap: " + dsiCalls.size());
        check(!hasPendingRetry(), "silent OK attempt cap must cancel retry");

        // Backward clock jump does not stick throttle; clock == 0L works (lastSentMs = MIN_VALUE).
        reset(1);
        clock = 0L;
        CarPlayWlanGuard.setClockForTest(0L);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        advanceAndEval(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS);
        check(dsiCalls.size() == 1, "dispatch at epoch clock works");
        l.responseSetRFActive(DSIWLAN.RESULT_RESULT_OK);
        clock = 500L; // backward jump from RF_OFF_SETTLE_DELAY_MS
        CarPlayWlanGuard.setClockForTest(clock);
        CarPlayWlanGuard.evaluateNow();
        check(dsiCalls.size() == 2, "backward clock jump must not stick throttle: " + dsiCalls);

        // Stale listener ignored after detach; throwing setNotification cleans up; throwing setRF recovers.
        detach(dsi);
        dsiCalls.clear();
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        advanceAndEval(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS);
        check(dsiCalls.isEmpty(), "stale listener must be ignored");

        throwOnSetNotif = true;
        check(attach(dsi) == null, "throwing setNotification must return null");
        throwOnSetNotif = false;
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        throwOnSetRf = true;
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        advanceAndEval(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS);
        check(hasPendingRetry(), "throw while awake must schedule retry");
        throwOnSetRf = false;
        advanceAndEval(CarPlayWlanGuard.CMD_THROTTLE_MS);
        check(dsiCalls.equals(Arrays.asList("setRF:true")), "must recover after throw: " + dsiCalls);

        // 8. Locked ChoiceModel wrappers + showPartialPopup + lastFactoryFw fallback.
        reset(1);
        AbstractModelBank bank = CarPlaySettingsUi.newBank();
        Method createModel = bank.getClass().getDeclaredMethod("createModel", int.class);
        createModel.setAccessible(true);
        createModel.invoke(bank, Integer.valueOf(229));
        createModel.invoke(bank, Integer.valueOf(20));
        HMIModel[] models = (HMIModel[]) field(AbstractModelBank.class, "models").get(bank);
        ChoiceModel wlanMode = (ChoiceModel) models[229];
        ChoiceModel wlanVis = (ChoiceModel) models[20];
        check(wlanMode != null && wlanVis != null, "WLAN ChoiceModels must be created");
        check(!wlanMode.getClass().equals(ChoiceModel.class), "2500229 must be wrapped");
        check(!wlanVis.getClass().equals(ChoiceModel.class), "2500020 must be wrapped");

        ChoiceListener stockListener = new ChoiceListener() {
            public void itemSelected(int id, int value, int unused, int terminal) {
                listenerEvents.add(id + "=" + value);
            }
            public void itemFocused(int id, int value, int unused, int terminal) {}
            public void keyPressed(int id, int key, int terminal) {}
            public void keyReleased(int id, int key, int terminal) {}
            public void keyTyped(int id, int key, int terminal) {}
            public void keyLongTyped(int id, int key, int terminal) {}
        };
        wlanMode.setChoiceListener(stockListener);
        wlanVis.setChoiceListener(stockListener);
        wlanMode.setValue(1);
        wlanVis.setValue(1);
        Method setChangeState = de.audi.atip.hmi.model.AbstractModel.class
            .getDeclaredMethod("setChangeState", int.class);
        setChangeState.setAccessible(true);
        setChangeState.invoke(wlanMode, Integer.valueOf(0));

        // Verify Factory captures lastFactoryFw even when fw is null.
        put(CarPlaySettingsUi.class, null, "fw", null);
        ConnectivityScreenFactory factory = CarPlaySettingsUi.newFactory(fw);

        wlanMode.itemSelected(0, 0);
        check(listenerEvents.isEmpty(), "locked 2500229 OFF must not reach stock listener");
        check(wlanMode.getValue() == 1, "locked 2500229 must stay 1");
        check(wlanMode.getChangeState() != 0, "locked 2500229 must force stateChanged/refresh");
        check(!wlanMode.isForceUpdateEnabled(), "forceUpdate flag must be restored");
        check(!directPpPopupCalled[0], "must use hmi.showPartialPopup (repaint), not getPopupManager().getPPManager().showPopup");
        check(shownPopups.equals(Arrays.asList(Integer.valueOf(CarPlaySettingsUi.POPUP_WLAN_OFF_LOCKED))),
            "expected off-locked popup via lastFactoryFw fallback, got " + shownPopups);
        put(CarPlaySettingsUi.class, null, "fw", fw);

        wlanVis.itemSelected(0, 0);
        check(listenerEvents.isEmpty(), "locked 2500020 Hidden must not reach stock listener");
        check(wlanVis.getValue() == 1, "locked 2500020 must stay 1");
        check(shownPopups.equals(Arrays.asList(
            Integer.valueOf(CarPlaySettingsUi.POPUP_WLAN_OFF_LOCKED),
            Integer.valueOf(CarPlaySettingsUi.POPUP_WLAN_VIS_LOCKED))),
            "expected vis-locked popup, got " + shownPopups);

        // Preserve non-binary value (e.g. 2) instead of coercing to 1.
        wlanMode.setValue(2);
        wlanMode.itemSelected(0, 0);
        check(wlanMode.getValue() == 2 && listenerEvents.isEmpty(),
            "locked OFF click must preserve existing value 2, got " + wlanMode.getValue());

        // Turning ON (1) always passes through with no popup.
        shownPopups.clear();
        wlanMode.itemSelected(1, 0);
        wlanVis.itemSelected(1, 0);
        check(listenerEvents.equals(Arrays.asList("2500229=1", "2500020=1")),
            "ON selections must pass through: " + listenerEvents);
        check(shownPopups.isEmpty(), "ON selection must not show popup");

        // Direct setValue(0) from DSI passes through; clicking 0 while 0 keeps 0 honestly and shows popup.
        listenerEvents.clear();
        wlanMode.setValue(0);
        check(wlanMode.getValue() == 0, "DSI setValue(0) must pass through");
        wlanMode.itemSelected(0, 0);
        check(listenerEvents.isEmpty() && wlanMode.getValue() == 0 && shownPopups.size() == 1,
            "OFF click while already 0 must stay 0 and show popup");

        // Pre-boot OFF passes through freely without silently swallowing.
        put(CarPlaySettingsUi.class, null, "wirelessCarPlayLoaded", Boolean.FALSE);
        shownPopups.clear();
        listenerEvents.clear();
        wlanMode.setValue(1);
        wlanMode.itemSelected(0, 0);
        check(listenerEvents.equals(Arrays.asList("2500229=0")) && shownPopups.isEmpty(),
            "pre-boot OFF must pass through without popup");
        put(CarPlaySettingsUi.class, null, "wirelessCarPlayLoaded", Boolean.TRUE);

        // When wireless disabled, OFF/Hidden pass through freely.
        setWirelessEnabled(false);
        shownPopups.clear();
        listenerEvents.clear();
        wlanMode.setValue(1);
        wlanMode.itemSelected(0, 0);
        wlanVis.itemSelected(0, 0);
        check(listenerEvents.equals(Arrays.asList("2500229=0", "2500020=0")),
            "unlocked OFF must pass through: " + listenerEvents);
        check(shownPopups.isEmpty(), "unlocked OFF must not show popup");

        // Factory partial popup stubs, construction, and fallback text lookup.
        IPartialPopupController[] stubs = factory.getPartialPopupStubs(0);
        boolean seenStock = false, seenOff = false, seenVis = false, seenHiddenWarn = false;
        for (int i = 0; i < stubs.length; i++) {
            int id = stubs[i].getID();
            if (id == 2500083) seenStock = true;
            if (id == CarPlaySettingsUi.POPUP_WLAN_OFF_LOCKED) seenOff = true;
            if (id == CarPlaySettingsUi.POPUP_WLAN_VIS_LOCKED) seenVis = true;
            if (id == CarPlaySettingsUi.POPUP_WLAN_SSID_HIDDEN_WARN) seenHiddenWarn = true;
        }
        check(seenStock && seenOff && seenVis && seenHiddenWarn,
            "stubs must include 2500083, 2509980, 2509981, 2509982");
        IPartialPopupController pOff = factory.getPartialPopup(CarPlaySettingsUi.POPUP_WLAN_OFF_LOCKED, 0);
        IPartialPopupController pVis = factory.getPartialPopup(CarPlaySettingsUi.POPUP_WLAN_VIS_LOCKED, 0);
        IPartialPopupController pHidden = factory.getPartialPopup(CarPlaySettingsUi.POPUP_WLAN_SSID_HIDDEN_WARN, 0);
        check(pOff instanceof PartialPopupController && pOff.getID() == CarPlaySettingsUi.POPUP_WLAN_OFF_LOCKED, "off popup valid");
        check(pVis instanceof PartialPopupController && pVis.getID() == CarPlaySettingsUi.POPUP_WLAN_VIS_LOCKED, "vis popup valid");
        check(pHidden instanceof PartialPopupController && pHidden.getID() == CarPlaySettingsUi.POPUP_WLAN_SSID_HIDDEN_WARN, "hidden-SSID popup valid");
        int[] vOff = ((PartialPopupController) pOff).getViewIDs();
        check(vOff == null || vOff.length == 0, "hint popup must not bind stock models");
        String tOff = factory.getText(CarPlaySettingsUi.TEXT_WLAN_OFF_LOCKED_POPUP);
        String tVis = factory.getText(CarPlaySettingsUi.TEXT_WLAN_VIS_LOCKED_POPUP);
        String tWarnHint = factory.getText(CarPlaySettingsUi.TEXT_WIRELESS_SSID_HIDDEN_WARN);
        String tWarnPop = factory.getText(CarPlaySettingsUi.TEXT_WLAN_SSID_HIDDEN_POPUP);
        check(tOff != null && tOff.length() > 10 && factory.getTextStatus(CarPlaySettingsUi.TEXT_WLAN_OFF_LOCKED_POPUP) == 8,
            "off popup fallback text missing");
        check(tVis != null && tVis.length() > 10 && factory.getTextStatus(CarPlaySettingsUi.TEXT_WLAN_VIS_LOCKED_POPUP) == 8,
            "vis popup fallback text missing");
        check(tWarnHint != null && tWarnHint.length() > 10 && factory.getTextStatus(CarPlaySettingsUi.TEXT_WIRELESS_SSID_HIDDEN_WARN) == 8,
            "hidden-SSID inline warning fallback text missing");
        check(tWarnPop != null && tWarnPop.length() > 10 && factory.getTextStatus(CarPlaySettingsUi.TEXT_WLAN_SSID_HIDDEN_POPUP) == 8,
            "hidden-SSID popup fallback text missing");

        // 8b. #164: In-MMI BroadcastSSID=0 inline warning & auto-enable on selectWirelessCarPlay(1).
        reset(1);
        put(CarPlaySettingsUi.class, null, "fw", fw);
        edtQueue.clear();
        dispatcherPresent[0] = true;
        onEdt[0] = false;
        de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController wirelessRow =
            new de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController();
        wirelessRow.setInfolineTextIdEnabled(CarPlaySettingsUi.TEXT_WIRELESS_CARPLAY_HINT);
        put(CarPlaySettingsUi.class, null, "wirelessCarPlayMenuItem", wirelessRow);
        l = attach(dsi);
        dsiCalls.clear();
        shownPopups.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_ON, 1);
        // Safe hidden profile: warning stays OFF while auto-enable runs.
        l.updateProfile(makeProfile(false, "AUDI_AP", "Secret1234", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        check(!CarPlayWlanGuard.isSsidHiddenWarningActive(),
            "safe hidden profile must not warn before auto-enable fails");
        check(wirelessRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRELESS_CARPLAY_HINT,
            "normal hint kept while auto-enable pending");
        // Exhaust setProfile failures (3x) -> queued on EDT (NOT written off-thread!), then applied on drain.
        advanceAndEval(CarPlayWlanGuard.SETTLE_DELAY_MS);
        l.responseSetProfile(DSIWLAN.RESULT_ERROR_GENERAL);
        check(!CarPlayWlanGuard.isSsidHiddenWarningActive(), "1st failure must not warn yet");
        advanceAndEval(CarPlayWlanGuard.CMD_THROTTLE_MS);
        l.responseSetProfile(DSIWLAN.RESULT_ERROR_GENERAL);
        advanceAndEval(CarPlayWlanGuard.CMD_THROTTLE_MS);
        l.responseSetProfile(DSIWLAN.RESULT_ERROR_GENERAL);
        check(CarPlayWlanGuard.isSsidHiddenWarningActive(),
            "exhausted profileGate with sSIDBroadcast=false must activate warning");
        check(wirelessRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRELESS_CARPLAY_HINT
                && !edtQueue.isEmpty(),
            "off-EDT guard callback must enqueue widget update instead of mutating widget off-thread");
        drainEdt.run();
        check(wirelessRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRELESS_SSID_HIDDEN_WARN,
            "exhausted profileGate must switch Wireless row Infoline to hidden-SSID warning on EDT");
        // Missing EventDispatcher must NOT write widgets off-thread.
        dispatcherPresent[0] = false;
        edtQueue.clear();
        l.updateProfile(makeProfile(true, "AUDI_AP", "Secret1234", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        check(!CarPlayWlanGuard.isSsidHiddenWarningActive(), "sSIDBroadcast=true clears guard warning");
        check(wirelessRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRELESS_SSID_HIDDEN_WARN
                && edtQueue.isEmpty(),
            "null dispatcher must skip off-thread widget write");
        dispatcherPresent[0] = true;
        // Resync on HMI thread (e.g. screen connected / menu sync) catches up cleanly.
        Method syncWarn = CarPlaySettingsUi.class.getDeclaredMethod("syncWirelessSsidWarning");
        syncWarn.setAccessible(true);
        syncWarn.invoke(null);
        check(wirelessRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRELESS_CARPLAY_HINT,
            "syncWirelessSsidWarning on EDT must restore normal hint");

        // DSI service replacement (attach dsi2 without detaching dsi1) must reset latch & sync UI,
        // and subsequent first unsafe hidden profile after screen rebuild must NOT be swallowed!
        l.updateProfile(makeProfile(false, "AUDI_AP", "", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        drainEdt.run();
        check(CarPlayWlanGuard.isSsidHiddenWarningActive()
                && wirelessRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRELESS_SSID_HIDDEN_WARN,
            "setup unsafe hidden warning before DSI swap");
        DSIWLAN dsi2 = proxy(DSIWLAN.class, new InvocationHandler() {
            public Object invoke(Object p, Method m, Object[] a) { return null; }
        });
        DSIWLANListener l2 = attach(dsi2);
        check(!CarPlayWlanGuard.isSsidHiddenWarningActive(), "DSI replacement must clear warning state");
        drainEdt.run();
        check(wirelessRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRELESS_CARPLAY_HINT,
            "DSI replacement must clear warning on existing row");
        // Simulate LRU screen rebuild while warning is false, then first callback on dsi2 is unsafe hidden profile.
        de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController rebuiltRow =
            new de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController();
        rebuiltRow.setInfolineTextIdEnabled(CarPlaySettingsUi.TEXT_WIRELESS_CARPLAY_HINT);
        put(CarPlaySettingsUi.class, null, "wirelessCarPlayMenuItem", rebuiltRow);
        l2.updateProfile(makeProfile(false, "AUDI_AP", "", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        drainEdt.run();
        check(CarPlayWlanGuard.isSsidHiddenWarningActive()
                && rebuiltRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRELESS_SSID_HIDDEN_WARN,
            "first unsafe hidden profile after DSI swap + screen rebuild must not be swallowed");
        put(CarPlaySettingsUi.class, null, "wirelessCarPlayMenuItem", wirelessRow);

        // Attempt 5 in-flight + redacted profile update while in-flight must NOT warn prematurely.
        reset(1);
        put(CarPlaySettingsUi.class, null, "fw", fw);
        edtQueue.clear();
        wirelessRow.setInfolineTextIdEnabled(CarPlaySettingsUi.TEXT_WIRELESS_CARPLAY_HINT);
        put(CarPlaySettingsUi.class, null, "wirelessCarPlayMenuItem", wirelessRow);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_ON, 1);
        l.updateProfile(makeProfile(false, "AUDI_AP", "Secret1234", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        advanceAndEval(CarPlayWlanGuard.SETTLE_DELAY_MS);
        for (int i = 0; i < CarPlayWlanGuard.MAX_ATTEMPTS_WITHOUT_CHANGE - 1; i++) {
            l.responseSetProfile(DSIWLAN.RESULT_RESULT_OK);
            advanceAndEval(CarPlayWlanGuard.CMD_THROTTLE_MS);
        }
        check(!CarPlayWlanGuard.isSsidHiddenWarningActive(),
            "attempt 5 still in flight must not warn prematurely");
        l.updateProfile(makeProfile(false, "AUDI_AP", "", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        check(!CarPlayWlanGuard.isSsidHiddenWarningActive(),
            "redacted profile update while setProfile is still in flight must wait for completion");
        l.responseSetProfile(DSIWLAN.RESULT_RESULT_OK);
        check(CarPlayWlanGuard.isSsidHiddenWarningActive(),
            "after attempt 5 completes with sSIDBroadcast=false warning must activate");
        drainEdt.run();
        check(wirelessRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRELESS_SSID_HIDDEN_WARN,
            "warning applied to row after attempt 5 finishes");

        // User enables visibility in MMI Wi-Fi -> warning clears immediately.
        l.updateProfile(makeProfile(true, "AUDI_AP", "Secret1234", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        drainEdt.run();
        check(!CarPlayWlanGuard.isSsidHiddenWarningActive(), "sSIDBroadcast=true must clear warning");
        check(wirelessRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRELESS_CARPLAY_HINT,
            "sSIDBroadcast=true must restore normal hint");

        // Temporary startup/standby/wake states must NOT trigger premature warning or popup.
        l.updateProfile(makeProfile(false, "AUDI_AP", "Secret1234", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        l.updateStartupState(DSIWLAN.STARTUPSTATES_SUS_BOOTING, 1);
        l.updateWlanEnabled(false, 1);
        shownPopups.clear();
        CarPlaySettingsUi.selectWirelessCarPlay(0, 0);
        CarPlaySettingsUi.selectWirelessCarPlay(1, 0);
        check(!CarPlayWlanGuard.isSsidHiddenWarningActive() && shownPopups.isEmpty(),
            "SUS_BOOTING + wlanEnabled=false must not warn or pop up: " + shownPopups);
        // Redacted key during SUS_BOOTING must also wait for SUS_READY/SUS_FAILED.
        l.updateWlanEnabled(true, 1);
        l.updateProfile(makeProfile(false, "AUDI_AP", "", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        check(!CarPlayWlanGuard.isSsidHiddenWarningActive(), "SUS_BOOTING suppresses unsafe-profile warning");
        // Explicit SUS_FAILED activates warning immediately (while awake).
        l.updateStartupState(DSIWLAN.STARTUPSTATES_SUS_FAILED, 1);
        check(CarPlayWlanGuard.isSsidHiddenWarningActive(), "SUS_FAILED with hidden SSID must warn");
        // Standby suppresses warning and wake grace schedules wakeup to re-enable warning on expiry.
        l.updateStartupState(DSIWLAN.STARTUPSTATES_SUS_READY, 1);
        setStandby(true);
        CarPlayWlanGuard.onPowerStandbyChanged();
        drainEdt.run();
        check(!CarPlayWlanGuard.isSsidHiddenWarningActive()
                && wirelessRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRELESS_CARPLAY_HINT,
            "standby must suppress warning");
        setStandby(false);
        CarPlayWlanGuard.onPowerStandbyChanged();
        check(!CarPlayWlanGuard.isSsidHiddenWarningActive() && hasPendingRetry(),
            "wake grace must suppress unsafe-profile warning and schedule wakeup");
        advanceAndEval(CarPlayWlanGuard.WAKE_GRACE_MS);
        drainEdt.run();
        check(CarPlayWlanGuard.isSsidHiddenWarningActive()
                && wirelessRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRELESS_SSID_HIDDEN_WARN,
            "warning must activate once wake grace expires");

        // Unsafe (redacted key) hidden profile when awake & READY: selectWirelessCarPlay(1) pops warning.
        setWirelessEnabled(false);
        CarPlayWlanGuard.onSettingsChanged();
        check(!CarPlayWlanGuard.isSsidHiddenWarningActive(), "wireless OFF must suppress warning");
        shownPopups.clear();
        CarPlaySettingsUi.selectWirelessCarPlay(1, 0);
        check(CarPlayWlanGuard.isSsidHiddenWarningActive(), "unsafe hidden profile must warn when wireless ON");
        check(wirelessRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRELESS_SSID_HIDDEN_WARN,
            "selectWirelessCarPlay(1) with unsafe hidden profile must update inline warning");
        check(shownPopups.equals(Arrays.asList(Integer.valueOf(CarPlaySettingsUi.POPUP_WLAN_SSID_HIDDEN_WARN))),
            "selectWirelessCarPlay(1) with unsafe hidden profile must show warning popup: " + shownPopups);

        // Safe hidden profile: selectWirelessCarPlay(1) auto-enables via setProfile(true) with NO warning popup.
        l.updateProfile(makeProfile(false, "AUDI_AP", "Secret1234", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        CarPlaySettingsUi.selectWirelessCarPlay(0, 0);
        dsiCalls.clear();
        shownPopups.clear();
        CarPlaySettingsUi.selectWirelessCarPlay(1, 0);
        check(dsiCalls.equals(Arrays.asList("setProfile:true:AUDI_AP")),
            "selectWirelessCarPlay(1) must auto-enable sSIDBroadcast=true immediately: " + dsiCalls);
        check(!CarPlayWlanGuard.isSsidHiddenWarningActive() && shownPopups.isEmpty(),
            "auto-enable path must not show warning popup: " + shownPopups);

        // RF_OFF arriving while setProfile is in flight + error response must NOT strand RF/profile recovery.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_ON, 1);
        l.updateProfile(makeProfile(false, "AUDI_AP", "Secret1234", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        advanceAndEval(CarPlayWlanGuard.SETTLE_DELAY_MS);
        check(dsiCalls.equals(Arrays.asList("setProfile:true:AUDI_AP")), "setup profile in-flight: " + dsiCalls);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        l.responseSetProfile(DSIWLAN.RESULT_ERROR_GENERAL);
        check(hasPendingRetry(), "RF_OFF during setProfile error must keep retry scheduled for RF recovery");
        advanceAndEval(CarPlayWlanGuard.RF_OFF_SETTLE_DELAY_MS);
        check(dsiCalls.equals(Arrays.asList("setProfile:true:AUDI_AP", "setRF:true")),
            "must recover RF after setProfile failure during RF_OFF: " + dsiCalls);

        // Round 2 P2 #1a: Late wlanEnabled=false during WAKE_GRACE_MS must keep warning wakeup timer.
        reset(1);
        put(CarPlaySettingsUi.class, null, "fw", fw);
        edtQueue.clear();
        wirelessRow.setInfolineTextIdEnabled(CarPlaySettingsUi.TEXT_WIRELESS_CARPLAY_HINT);
        put(CarPlaySettingsUi.class, null, "wirelessCarPlayMenuItem", wirelessRow);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_ON, 1);
        l.updateProfile(makeProfile(false, "AUDI_AP", "Secret1234", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        setStandby(true);
        CarPlayWlanGuard.onPowerStandbyChanged();
        setStandby(false);
        CarPlayWlanGuard.onPowerStandbyChanged();
        l.updateWlanEnabled(false, 1);
        check(!CarPlayWlanGuard.isSsidHiddenWarningActive() && hasPendingRetry(),
            "late wlanEnabled=false during WAKE_GRACE_MS must keep wakeup timer for warning");
        advanceAndEval(CarPlayWlanGuard.WAKE_GRACE_MS);
        drainEdt.run();
        check(CarPlayWlanGuard.isSsidHiddenWarningActive()
                && wirelessRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRELESS_SSID_HIDDEN_WARN,
            "late wlanEnabled=false warning must refresh row when WAKE_GRACE_MS expires");

        // Round 2 P2 #1b: setProfile in flight -> ClampS 1->0 -> redacted profile -> error response keeps warning wakeup.
        reset(1);
        put(CarPlaySettingsUi.class, null, "fw", fw);
        edtQueue.clear();
        wirelessRow.setInfolineTextIdEnabled(CarPlaySettingsUi.TEXT_WIRELESS_CARPLAY_HINT);
        put(CarPlaySettingsUi.class, null, "wirelessCarPlayMenuItem", wirelessRow);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_ON, 1);
        l.updateProfile(makeProfile(false, "AUDI_AP", "Secret1234", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        advanceAndEval(CarPlayWlanGuard.SETTLE_DELAY_MS);
        CarPlayWlanGuard.onClampSChanged(1, 0);
        l.updateProfile(makeProfile(false, "AUDI_AP", "", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        l.responseSetProfile(DSIWLAN.RESULT_ERROR_GENERAL);
        check(!CarPlayWlanGuard.isSsidHiddenWarningActive() && hasPendingRetry(),
            "response during ClampS hold with redacted hidden profile must keep warning wakeup timer");
        advanceAndEval(CarPlayWlanGuard.CLAMP_S_OFF_SETTLE_MS);
        drainEdt.run();
        check(CarPlayWlanGuard.isSsidHiddenWarningActive()
                && wirelessRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRELESS_SSID_HIDDEN_WARN,
            "warning must refresh row when ClampS hold expires");

        // Round 2 P2 #2: Paused CMD_PROFILE without reply must expire after CMD_THROTTLE_MS and show warning.
        reset(1);
        put(CarPlaySettingsUi.class, null, "fw", fw);
        edtQueue.clear();
        wirelessRow.setInfolineTextIdEnabled(CarPlaySettingsUi.TEXT_WIRELESS_CARPLAY_HINT);
        put(CarPlaySettingsUi.class, null, "wirelessCarPlayMenuItem", wirelessRow);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_ON, 1);
        l.updateProfile(makeProfile(false, "AUDI_AP", "Secret1234", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        advanceAndEval(CarPlayWlanGuard.SETTLE_DELAY_MS);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_NOT_ALLOWED, 1);
        check(!CarPlayWlanGuard.isSsidHiddenWarningActive() && hasPendingRetry(),
            "blocked RF while CMD_PROFILE is in flight must keep flight watchdog");
        advanceAndEval(CarPlayWlanGuard.CMD_THROTTLE_MS);
        drainEdt.run();
        check(CarPlayWlanGuard.isSsidHiddenWarningActive()
                && wirelessRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRELESS_SSID_HIDDEN_WARN
                && dsiCalls.equals(Arrays.asList("setProfile:true:AUDI_AP")),
            "paused CMD_PROFILE must expire on watchdog and activate warning without sending new commands: " + dsiCalls);

        // Round 2 P2 #3: RF_OFF then updateProfile(null, 0) + missing reply must NOT strand RF recovery,
        // both before watchdog expiry and at/after watchdog expiry.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_ON, 1);
        l.updateProfile(makeProfile(false, "AUDI_AP", "Secret1234", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        advanceAndEval(CarPlayWlanGuard.SETTLE_DELAY_MS);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        l.updateProfile(null, 0);
        check(hasPendingRetry(), "invalidating profile while RF_OFF is needed must keep watchdog");
        advanceAndEval(CarPlayWlanGuard.CMD_THROTTLE_MS);
        check(dsiCalls.equals(Arrays.asList("setProfile:true:AUDI_AP", "setRF:true")),
            "RF recovery must run after invalidated CMD_PROFILE watchdog expires: " + dsiCalls);

        // Round 3 P2 #1: updateProfile(null, 0) arriving AT watchdog expiry must still trigger RF recovery.
        reset(1);
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_ON, 1);
        l.updateProfile(makeProfile(false, "AUDI_AP", "Secret1234", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        advanceAndEval(CarPlayWlanGuard.SETTLE_DELAY_MS);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        advance(CarPlayWlanGuard.CMD_THROTTLE_MS);
        l.updateProfile(null, 0);
        check(dsiCalls.equals(Arrays.asList("setProfile:true:AUDI_AP", "setRF:true")),
            "updateProfile(null) at watchdog expiry must recover RF immediately: " + dsiCalls);

        // Round 4 P2: ClampS expiry before RF_OFF settle + screen rebuild before expiry eval must
        // (a) schedule earliest power-hold deadline without shortening RF hold, and
        // (b) record displayed warning so subsequent visible profile clears the rebuilt row.
        reset(1);
        put(CarPlaySettingsUi.class, null, "fw", fw);
        edtQueue.clear();
        l = attach(dsi);
        dsiCalls.clear();
        sendReadyEnabled(l);
        l.updateRole(DSIWLAN.ROLES_ROLE_AP, 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_ON, 1);
        l.updateProfile(makeProfile(true, "AUDI_AP", "Secret1234", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        CarPlayWlanGuard.onClampSChanged(1, 0);
        advance(CarPlayWlanGuard.CLAMP_S_OFF_SETTLE_MS - 1000L);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_OFF, 1);
        l.updateProfile(makeProfile(false, "AUDI_AP", "", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        long expectedWarnAt = clock + 1000L;
        long pendingAt = ((Long) get(CarPlayWlanGuard.class, null, "pendingRetryAtMs")).longValue();
        check(pendingAt == expectedWarnAt,
            "must schedule earliest ClampS warning deadline (" + expectedWarnAt + "), got " + pendingAt);
        // Simulate screen rebuild after ClampS expiry BEFORE the timer runs, then SSID becomes visible + RF_ON.
        advance(2000L);
        de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController crossRow =
            new de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController();
        Method sampleUi = CarPlayWlanGuard.class.getDeclaredMethod("sampleSsidHiddenWarningForUi");
        sampleUi.setAccessible(true);
        boolean displayedWarn = ((Boolean) sampleUi.invoke(null)).booleanValue();
        crossRow.setInfolineTextIdEnabled(displayedWarn
            ? CarPlaySettingsUi.TEXT_WIRELESS_SSID_HIDDEN_WARN : CarPlaySettingsUi.TEXT_WIRELESS_CARPLAY_HINT);
        put(CarPlaySettingsUi.class, null, "wirelessCarPlayMenuItem", crossRow);
        check(displayedWarn && crossRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRELESS_SSID_HIDDEN_WARN,
            "rebuilt row after ClampS expiry must display warning");
        l.updateProfile(makeProfile(true, "AUDI_AP", "Secret1234", DSIWLAN.AUTHENTICATIONMODELS_AM_PSK), 1);
        l.updateRFActive(DSIWLAN.RFSTATES_RF_ON, 1);
        drainEdt.run();
        check(!CarPlayWlanGuard.isSsidHiddenWarningActive()
                && crossRow.getInfolineTextIdEnabled() == CarPlaySettingsUi.TEXT_WIRELESS_CARPLAY_HINT,
            "visible profile after pre-eval rebuild must clear warning on rebuilt row");
        put(CarPlaySettingsUi.class, null, "wirelessCarPlayMenuItem", null);

        // 9. Unsolicited WLAN hotspot SIM popup suppression (ApplicationErrorHandlerHotspot).
        reset(1);
        check(CarPlayWlanGuard.shouldSuppressHotspotError(3),
            "installed + wireless ON + Car Wi-Fi Internet OFF must suppress hotspot error");
        setWifiInternetEnabled(true);
        check(!CarPlayWlanGuard.shouldSuppressHotspotError(3),
            "Car Wi-Fi Internet ON must restore stock hotspot error check");
        setWifiInternetEnabled(false);
        setWirelessEnabled(false);
        check(!CarPlayWlanGuard.shouldSuppressHotspotError(3),
            "wireless OFF must restore stock hotspot error check");
        setWirelessEnabled(true);
        put(CarPlaySettingsUi.class, null, "wirelessCarPlayLoaded", Boolean.FALSE);
        check(!CarPlayWlanGuard.shouldSuppressHotspotError(3),
            "pre-boot must not suppress hotspot error before setting is loaded");
        put(CarPlaySettingsUi.class, null, "wirelessCarPlayLoaded", Boolean.TRUE);
        reset(0);
        check(!CarPlayWlanGuard.shouldSuppressHotspotError(3),
            "wired-only install must not suppress hotspot error");

        // Exercise real patched ApplicationErrorHandlerHotspot#isActionRequired() with real stock AnnoyingOrange.
        Unsafe u = unsafe();
        Class<?> orangeCls = Class.forName("de.audi.app.data.core.online.AnnoyingOrange");
        Class<?> hotspotCls = Class.forName("de.audi.app.data.core.online.ApplicationErrorHandlerHotspot");
        Object orange = u.allocateInstance(orangeCls);
        Class<?> timerCls = Class.forName("de.audi.atip.timer.Timer");
        put(orangeCls, orange, "clampSTimer", u.allocateInstance(timerCls));
        put(orangeCls, orange, "reconnectTimer", u.allocateInstance(timerCls));
        put(orangeCls, orange, "isStartupTimerFinished", Boolean.TRUE);
        put(orangeCls, orange, "isClampS", Boolean.TRUE);
        put(orangeCls, orange, "isReconnect", Boolean.FALSE);
        Object hotspot = u.allocateInstance(hotspotCls);
        put(hotspotCls, hotspot, "orange", orange);
        put(hotspotCls, hotspot, "isErrorStable", Boolean.TRUE);
        put(hotspotCls, hotspot, "errorShown", Boolean.FALSE);
        put(hotspotCls, hotspot, "roamingDeactivatedShown", Boolean.FALSE);
        Method updateAppState = hotspotCls.getDeclaredMethod("updateApplicationState", int.class, boolean.class, boolean.class);
        updateAppState.setAccessible(true);
        Method isActionRequired = hotspotCls.getDeclaredMethod("isActionRequired");
        isActionRequired.setAccessible(true);
        Method roamingDeactivated = hotspotCls.getDeclaredMethod("roamingSettingDeactivatedByUser");
        roamingDeactivated.setAccessible(true);

        // Simulate iPhone joining MMI Wi-Fi AP (ConnectedClientList -> wlanHotspotActive(true), context=CONTEXT_NONE).
        updateAppState.invoke(hotspot, Integer.valueOf(0), Boolean.TRUE, Boolean.FALSE);

        int[] simLessErrors = new int[]{ 1, 2, 3, 4, 5, 12, 14, 15, 18 };
        reset(1);
        for (int i = 0; i < simLessErrors.length; i++) {
            int err = simLessErrors[i];
            put(hotspotCls, hotspot, "errorWlan", Integer.valueOf(err));
            check(!((Boolean) isActionRequired.invoke(hotspot)).booleanValue(),
                "wireless active + Car Wi-Fi Internet OFF must suppress hotspot popup for errorWlan=" + err);
        }

        // Turning Car Wi-Fi Internet ON restores stock hotspot popup for SIM-absent errors.
        setWifiInternetEnabled(true);
        put(hotspotCls, hotspot, "errorWlan", Integer.valueOf(3)); // ERROR_SIM_STATE_NA
        check(((Boolean) isActionRequired.invoke(hotspot)).booleanValue(),
            "Car Wi-Fi Internet ON must allow stock hotspot popup for ERROR_SIM_STATE_NA");

        // Disabling Wireless CarPlay restores stock hotspot popup, while keeping stock roaming suppression intact.
        setWifiInternetEnabled(false);
        setWirelessEnabled(false);
        put(hotspotCls, hotspot, "errorWlan", Integer.valueOf(3));
        check(((Boolean) isActionRequired.invoke(hotspot)).booleanValue(),
            "wireless OFF must allow stock hotspot popup for ERROR_SIM_STATE_NA");
        put(hotspotCls, hotspot, "errorWlan", Integer.valueOf(18)); // ERROR_ROAMING_DEACTIVATED
        check(((Boolean) isActionRequired.invoke(hotspot)).booleanValue(),
            "wireless OFF must allow roaming error before user deactivation");
        roamingDeactivated.invoke(hotspot);
        check(!((Boolean) isActionRequired.invoke(hotspot)).booleanValue(),
            "stock roamingDeactivatedShown suppression must still work when wireless OFF");
        put(hotspotCls, hotspot, "errorWlan", Integer.valueOf(17)); // ERROR_DATA_DEACTIVATED
        check(!((Boolean) isActionRequired.invoke(hotspot)).booleanValue(),
            "stock ERROR_DATA_DEACTIVATED must remain non-error");

        // Wired-only unit keeps 100% stock hotspot behavior.
        reset(0);
        put(hotspotCls, hotspot, "errorWlan", Integer.valueOf(3));
        check(((Boolean) isActionRequired.invoke(hotspot)).booleanValue(),
            "wired-only must keep stock hotspot popup for ERROR_SIM_STATE_NA");

        // Restore clean default state for any shared harness.
        reset(0);
        System.out.println("CarPlayWlanGuardTest: PASS");
    }
}
