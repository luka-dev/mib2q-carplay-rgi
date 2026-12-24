import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.connectivity.SmartphoneTransportIcons;
import com.luka.carplay.core.TransportDevicePolicy;
import de.audi.app.terminalmode.*;
import de.audi.app.terminalmode.device.*;
import de.audi.app.terminalmode.dsi.smartphoneintegration.ISmartphoneIntegrationDSIController;
import de.audi.app.terminalmode.hmi.NewDeviceHMIHandler;
import de.audi.atip.hmi.model.*;
import de.audi.atip.hmi.modelaccess.*;
import de.esolutions.hmi.widgets.audi.base.AbstractScreenWidget;
import de.esolutions.hmi.widgets.audi.base.AbstractWidget;
import de.esolutions.hmi.widgets.audi.base.widgets.AbstractWidgetController;
import de.esolutions.hmi.widgets.audi.evo.widgets.IconController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.list.IListWidgetDataAccess;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.list.ListController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.list.ListItemFactory;
import de.audi.atip.log.LogChannel;
import de.audi.atip.interapp.terminalmode.TerminalModeDevice;
import de.audi.atip.utils.dispatching.IDispatcher;
import de.audi.atip.utils.generics.*;
import de.esolutions.fw.util.commons.timeout.ITimeSource;
import org.dsi.ifc.smartphoneintegration.Device;
import sun.misc.Unsafe;
import java.io.*;
import java.lang.reflect.*;
import java.util.*;

/** Executes patched stock constructors/popups, unmodified stock Yes/No,
 * TMDevice stream persistence, and the native Java rediscovery state method.
 * Hardware, model bank and dispatcher edges are substituted. */
public final class TransportDevicePolicyTest {
    static final Unsafe U;
    static {
        try { Field f=Unsafe.class.getDeclaredField("theUnsafe"); f.setAccessible(true); U=(Unsafe)f.get(null); }
        catch (Exception e) { throw new AssertionError(e); }
    }
    static final LogChannel LOG = new LogChannel() {
        public void log(int a,String b,Object c,Object d,Object e,Object f,long g,long h,long i,int j,Throwable k) { }
        public void log(int a,int b,Object c,Object d,Object e,Object f,long g,long h,long i,int j,Throwable k) { }
    };
    interface Call { Object run(String method,Object[] args) throws Exception; }
    static <T> T proxy(Class<T> type, Call call) {
        return type.cast(Proxy.newProxyInstance(type.getClassLoader(),new Class[]{type},(p,m,a)->{
            if (m.getName().equals("toString")) return type.getName();
            if (m.getName().equals("hashCode")) return System.identityHashCode(p);
            if (m.getName().equals("equals")) return p==a[0];
            return call.run(m.getName(),a);
        }));
    }
    static void check(boolean ok,String message) { if (!ok) throw new AssertionError(message); }
    static void put(Object obj,String name,Object value) throws Exception {
        Field field=obj.getClass().getDeclaredField(name); field.setAccessible(true); field.set(obj,value);
    }
    static Object get(Object obj,String name) throws Exception {
        Field field=obj.getClass().getDeclaredField(name); field.setAccessible(true); return field.get(obj);
    }
    static TMDevice phone(String address) {
        return new TMDevice(new TMDeviceID(address,SmartphoneManager.SmartphoneType.CARPLAY));
    }
    static final class Fixture {
        final Map<Integer,Integer> values=new HashMap<>();
        final IContext context;
        final NewDeviceHMIHandler handler;
        final TMDeviceControl control;
        final TMDevice device;
        int activates, deactivates;
        Fixture(TMDevice phone) throws Exception {
            device=phone;
            control=(TMDeviceControl)U.allocateInstance(TMDeviceControl.class);
            put(control,"tmDevice",device); put(control,"lc",LOG); put(control,"logTag","transport-test");
            put(control,"dispatcher",proxy(IDispatcher.class,(n,a)->{
                if (n.equals("execute")) { ((Runnable)a[0]).run(); return null; }
                if (n.equals("isDispatchThread")) return true;
                throw new AssertionError(n);
            }));
            put(control,"deviceControlToDeviceManager",proxy(TMDeviceControl.IDeviceControlToDeviceManager.class,(n,a)->{
                if (n.equals("requestActivation")) activates++;
                else if (n.equals("requestDeactivation")) deactivates++;
                else check(n.equals("notifyAboutChange"),n);
                return null;
            }));
            put(control,"timeSource",proxy(ITimeSource.class,(n,a)->1234L));
            context=proxy(IContext.class,(n,a)->{
                if (n.equals("getChoiceModel")) {
                    final int id=(Integer)a[0];
                    return proxy(ChoiceModelApp.class,(mn,ma)->{
                        if (mn.equals("setValue")) values.put(id,(Integer)ma[0]);
                        else if (mn.equals("getValue")) return values.containsKey(id)?values.get(id):0;
                        return null;
                    });
                }
                if (n.equals("getConfiguration")) return proxy(ITerminalModeConfiguration.class,(mn,ma)->false);
                throw new AssertionError(n);
            });
            handler=(NewDeviceHMIHandler)U.allocateInstance(NewDeviceHMIHandler.class);
            put(handler,"context",context); put(handler,"logger",LOG);
            put(handler,"newDevicesToBeActivated",Generics.newArrayList());
            put(handler,"deviceManager",proxy(IDeviceManager.class,(n,a)->{
                check(n.equals("control") && a[0]==device,"wrong phone control"); return control;
            }));
            Class strategy=Class.forName("de.audi.app.terminalmode.hmi.NewDeviceHMIHandler$IShowScreenStrategy");
            put(handler,"showScreenStrategy",proxy(strategy,(n,a)->null));
        }
        int remember() { return values.containsKey(3200034)?values.get(3200034):0; }
        void disclaimer() { handler.setDisclaimerDevice(device); }
        void popup(GList devices) throws Exception {
            Method m=NewDeviceHMIHandler.class.getDeclaredMethod("showScreen",GList.class,String.class);
            m.setAccessible(true); m.invoke(handler,devices,"test discovery");
        }
        void press(boolean yes) throws Exception {
            Class c=Class.forName("de.audi.app.terminalmode.hmi.NewDeviceHMIHandler$"+(yes?10:11));
            Constructor ctor=c.getDeclaredConstructor(NewDeviceHMIHandler.class); ctor.setAccessible(true);
            Object button=ctor.newInstance(handler);
            Method m=c.getDeclaredMethod("accept",ButtonModelApp.class); m.setAccessible(true);
            m.invoke(button,proxy(ButtonModelApp.class,(n,a)->n.equals("fireEvent")?Boolean.TRUE:null));
        }
        void rediscover(TMDevice loaded) throws Exception {
            put(control,"tmDevice",loaded);
            String base="de.audi.app.terminalmode.device.TMDeviceControl$SM";
            Object sm=U.allocateInstance(Class.forName(base)); put(sm,"this$0",control);
            Object state=U.allocateInstance(Class.forName(base+"$BaseState")); put(state,"this$1",sm);
            Object discovered=U.allocateInstance(Class.forName(base+"$BaseState$DiscoveredState"));
            put(discovered,"this$2",state);
            Method enter=discovered.getClass().getDeclaredMethod("enter",Class.forName("de.audi.atip.utils.statemachine.Message"));
            enter.invoke(discovered,new Object[]{null});
        }
    }
    static TMDevice persist(TMDevice device) throws Exception {
        ByteArrayOutputStream bytes=new ByteArrayOutputStream();
        device.writeToStream(new DataOutputStream(bytes));
        return (TMDevice)TMDevice.CREATOR.readFromStream(new DataInputStream(new ByteArrayInputStream(bytes.toByteArray())));
    }
    static void presentationAndStockOwnership() throws Exception {
        int[] disconnects={0};
        ISmartphoneIntegrationDSIController dsi=proxy(ISmartphoneIntegrationDSIController.class,(n,a)->{
            check(n.equals("disconnectDevice") && (Integer)a[0]==101,"wrong transport disconnected");
            disconnects[0]++; return null;
        });
        Device raw=new Device(101,"iPhone Луки",2,"wireless-hash",2);
        PhysicalDevice physical=new PhysicalDevice(raw,dsi);
        check(raw.deviceName.equals("iPhone Луки"),"mutated shared DSI object");
        Device display=physical.getDevice();
        check(display.deviceName.equals("iPhone Луки"),"unexpected name prefix");
        check(display.deviceID==101 && display.deviceAddress.equals("wireless-hash") && display.connectionType==2,"changed identity/transport");
        check(TransportDevicePolicy.isWirelessAddress("wireless-hash"),"missed WLAN tracking for CARPLAY");
        Device verified=new PhysicalDevice(new Device(102,"LuKa's iPhone",2,"verified-wlan",4),null).getDevice();
        check(verified.deviceName.equals("LuKa's iPhone"),"unexpected name mutation for CARPLAYVERIFIED");
        check(TransportDevicePolicy.isWirelessAddress("verified-wlan"),"missed WLAN tracking for CARPLAYVERIFIED (method=4)");
        Device wired=new PhysicalDevice(new Device(42,"iPhone Луки",1,"usb-hash",4),null).getDevice();
        check(wired.deviceName.equals("iPhone Луки"),"unexpected wired name mutation");
        check(!TransportDevicePolicy.isWirelessAddress("usb-hash"),"misclassified USB device as wireless");
        check(!phone(wired.deviceAddress).getUniqueID().equals(phone(display.deviceAddress).getUniqueID()),"transports merged");
        check(TransportDevicePolicy.presentation(new Device(42,"Apple Inc.-iPhone",1,"usb-hash",2)).deviceName.equals("Apple Inc.-iPhone"),"broke native placeholder retention");
        check(TransportDevicePolicy.presentation(new Device(1,"Other",1,"other",1)).deviceName.equals("Other"),"renamed non-CarPlay device");

        // Native Connection Manager icon resolution (including offline persisted bt: keys)
        check(SmartphoneTransportIcons.BITMAP_WIFI == 312 && SmartphoneTransportIcons.BITMAP_USB == 936, "wrong OEM icon bitmap IDs");
        check(SmartphoneTransportIcons.resolveIconIndex("TMDeviceID [address=bt:54:D4:A9:52:E2:F8, smartphoneType=CARPLAY]") == SmartphoneTransportIcons.ICON_WIFI, "missed persisted bt: wireless icon");
        check(SmartphoneTransportIcons.resolveIconIndex("TMDeviceID [address=verified-wlan, smartphoneType=CARPLAY]") == SmartphoneTransportIcons.ICON_WIFI, "missed recorded WLAN icon");
        check(SmartphoneTransportIcons.resolveIconIndex("TMDeviceID [address=usb-hash, smartphoneType=CARPLAY]") == SmartphoneTransportIcons.ICON_USB, "missed USB icon");
        check(SmartphoneTransportIcons.resolveIconIndex("TMDeviceID [address=00008130-00112233, smartphoneType=CARPLAY]") == SmartphoneTransportIcons.ICON_USB, "missed persisted USB icon");
        check(SmartphoneTransportIcons.resolveIconIndex("") == -1 && SmartphoneTransportIcons.resolveIconIndex(null) == -1, "empty key should not map to icon");
        TMDeviceControl first=(TMDeviceControl)U.allocateInstance(TMDeviceControl.class);
        TMDeviceControl second=(TMDeviceControl)U.allocateInstance(TMDeviceControl.class);
        physical.addTMDeviceControl(first); physical.addTMDeviceControl(second);
        check(!physical.disconnectDevice(first) && disconnects[0]==0,"lost conservative stock multi-mode ownership");
        physical.connectDevice(second);
        check(!physical.disconnectDevice(first) && disconnects[0]==0,"disconnected another active mode");
        check(physical.disconnectDevice(second) && disconnects[0]==1,"stock disconnect did not run");

        // Wired USB CarPlay idle disconnectDevice is blocked (prevents SI->media iPod takeover),
        // while active Wired CarPlay disconnectDevice (after connectDevice) and non-CarPlay USB pass through.
        int[] usbDisconnects={0};
        ISmartphoneIntegrationDSIController usbDsi=proxy(ISmartphoneIntegrationDSIController.class,(n,a)->{
            check(n.equals("disconnectDevice"),"unexpected DSI call: "+n);
            usbDisconnects[0]++; return null;
        });
        PhysicalDevice wiredPhysical=new PhysicalDevice(new Device(42,"iPhone Луки",1,"usb-hash",4),usbDsi);
        TMDeviceControl wiredCtrl=(TMDeviceControl)U.allocateInstance(TMDeviceControl.class);
        wiredPhysical.addTMDeviceControl(wiredCtrl);
        check(!wiredPhysical.disconnectDevice(wiredCtrl) && usbDisconnects[0]==0,
              "idle wired USB CarPlay disconnectDevice leaked to SI (would mount iPod!)");
        wiredPhysical.connectDevice(wiredCtrl);
        check(wiredPhysical.disconnectDevice(wiredCtrl) && usbDisconnects[0]==1,
              "active wired USB CarPlay disconnectDevice was blocked!");

        // Stale PhysicalDevice.CONNECTED left after failed Connecting or CleaningUpAndDisconnecting:
        // once TMDevice returned to ATTACHED, idle disconnectDevice MUST still be blocked (no iPod),
        // whereas ConnectionState.ACTIVE continues to pass through.
        TMDevice staleTm = phone("usb-hash-stale");
        put(staleTm, "connectionState", TMDevice.ConnectionState.ATTACHED);
        TMDeviceControl staleCtrl = (TMDeviceControl)U.allocateInstance(TMDeviceControl.class);
        put(staleCtrl, "tmDevice", staleTm);
        PhysicalDevice stalePhysical = new PhysicalDevice(new Device(44,"iPhone Stale",1,"usb-hash-stale",4), usbDsi);
        stalePhysical.addTMDeviceControl(staleCtrl);
        stalePhysical.connectDevice(staleCtrl);
        check(!stalePhysical.disconnectDevice(staleCtrl) && usbDisconnects[0]==1,
              "stale CONNECTED USB CarPlay in ATTACHED state leaked to SI (would mount iPod!)");
        put(staleTm, "connectionState", TMDevice.ConnectionState.ACTIVE);
        check(stalePhysical.disconnectDevice(staleCtrl) && usbDisconnects[0]==2,
              "ACTIVE USB CarPlay disconnectDevice was blocked!");

        // Patched CarPlayDSIManager$2.execute returns immediately without touching CommandList
        // when CarPlay call/speech audio focus hold is active.
        Class pauseActionCls = Class.forName("de.audi.app.terminalmode.smartphone.carplay.CarPlayDSIManager$2");
        Object pauseAction = U.allocateInstance(pauseActionCls);
        Method pauseExec = pauseActionCls.getMethod("execute",
            de.audi.tghu.command.CommandList.class,
            de.audi.app.terminalmode.statemachine.TMState.class,
            de.audi.app.terminalmode.statemachine.IRequestor.class,
            long.class);
        pauseExec.setAccessible(true);
        Field holdField = de.audi.app.terminalmode.dsi.carplay.CarplayDSILifecycleController.class
            .getDeclaredField("lastPhoneOrSpeechAudioMs");
        holdField.setAccessible(true);
        Field activeField = com.luka.carplay.core.CarPlayApp.class.getDeclaredField("active");
        activeField.setAccessible(true);
        long prevHold = holdField.getLong(null);
        boolean prevActive = activeField.getBoolean(null);
        try {
            activeField.setBoolean(null, true);
            holdField.setLong(null, System.currentTimeMillis());
            // Passing null CommandList/this$0 proves execute() returned before logging or enqueuing!
            pauseExec.invoke(pauseAction, new Object[]{null, null, null, new Long(0L)});
        } finally {
            holdField.setLong(null, prevHold);
            activeField.setBoolean(null, prevActive);
        }

        PhysicalDevice aaPhysical=new PhysicalDevice(new Device(43,"Pixel",1,"aa-hash",1),usbDsi);
        TMDeviceControl aaCtrl=(TMDeviceControl)U.allocateInstance(TMDeviceControl.class);
        aaPhysical.addTMDeviceControl(aaCtrl);
        check(aaPhysical.disconnectDevice(aaCtrl) && usbDisconnects[0]==3,
              "non-CarPlay Android Auto disconnectDevice was altered");
    }
    static final class SpyControl extends TMDeviceControl {
        int[] act, deact;
        SpyControl() { super(null, null, null, null, null, null, null); }
        public void activateDevice() { act[0]++; }
        public void deactivateDevice() { deact[0]++; }
    }
    static TMDeviceControl makeSpy(int[] act, int[] deact) throws Exception {
        SpyControl s = (SpyControl)U.allocateInstance(SpyControl.class);
        s.act = act; s.deact = deact;
        return s;
    }
    static void usbHandoverAndChargeOnly() throws Exception {
        // Exercise the ACTUAL patched AutomaticDeviceActivator$EventListener and NewDeviceHMIHandler!
        TMDevice wirelessPhone=phone("bt:54:D4:A9:52:E2:F8");
        TMDevice wirelessPhone2=phone("bt:11:22:33:44:55:66");
        TMDevice usbPhone=phone("usb-hash");
        TMDevice otherUsbPhone=phone("usb-other-hash");
        Method setName = TMDevice.class.getDeclaredMethod("setName", String.class);
        setName.setAccessible(true);
        setName.invoke(wirelessPhone, "Luka's iPhone");
        setName.invoke(usbPhone, "Luka's iPhone");
        setName.invoke(otherUsbPhone, "Guest iPhone");
        usbPhone.setUserAcceptState(TMDevice.UserAcceptState.DISCLAIMER_ACCEPTED);
        otherUsbPhone.setUserAcceptState(TMDevice.UserAcceptState.DISCLAIMER_ACCEPTED);
        wirelessPhone2.setUserAcceptState(TMDevice.UserAcceptState.DISCLAIMER_ACCEPTED);

        int[] usbAct={0}, usbDeact={0}, wl2Act={0}, wl2Deact={0};
        TMDeviceControl usbSpy = makeSpy(usbAct, usbDeact);
        TMDeviceControl wl2Spy = makeSpy(wl2Act, wl2Deact);
        IDeviceManager dm = proxy(IDeviceManager.class, (n, a) -> {
            check(n.equals("control"), "unexpected IDeviceManager call: " + n);
            return (a[0] == usbPhone || a[0] == otherUsbPhone) ? usbSpy : wl2Spy;
        });
        AutomaticDeviceActivator activator = (AutomaticDeviceActivator)U.allocateInstance(AutomaticDeviceActivator.class);
        put(activator, "logger", LOG);
        put(activator, "deviceManager", dm);
        put(activator, "configuration", proxy(ITerminalModeConfiguration.class, (n, a) -> false));
        put(activator, "activeDevice", wirelessPhone);
        put(activator, "activeDevicePreference", proxy(de.audi.atip.utils.reactive.properties.Preference.class,
            (n, a) -> n.equals("get") ? "no_lastmode_id" : null));

        Class listenerCls = Class.forName("de.audi.app.terminalmode.AutomaticDeviceActivator$EventListener");
        Object listener = U.allocateInstance(listenerCls);
        put(listener, "this$0", activator);
        Method ready = listenerCls.getDeclaredMethod("readyForActivation", TMDevice.class);
        ready.setAccessible(true);

        try {
            // 1) USB CarPlay = ON + Wireless active + SAME phone -> wired USB hands over to activateDevice()!
            CarPlaySettingsUi.selectUsbCarPlay(1);
            TransportDevicePolicy.setActiveDeviceForTest(wirelessPhone, true);
            ready.invoke(listener, usbPhone);
            check(usbAct[0] == 1 && usbDeact[0] == 0,
                  "USB CarPlay=ON same phone over active Wireless did not activate wired CarPlay: act=" + usbAct[0] + " deact=" + usbDeact[0]);

            // 1b) USB CarPlay = ON + Wireless active + DIFFERENT phone -> keep Wireless active, USB charge-only!
            ready.invoke(listener, otherUsbPhone);
            check(usbAct[0] == 1 && usbDeact[0] == 0,
                  "USB CarPlay=ON different phone over active Wireless triggered action: act=" + usbAct[0] + " deact=" + usbDeact[0]);
            TMDevice trimUsb = phone("usb-trim");
            setName.invoke(trimUsb, " luka's iphone ");
            check(TransportDevicePolicy.shouldHandoverToUsb(trimUsb, wirelessPhone),
                  "same phone with case/whitespace difference should hand over");
            TMDevice namelessUsb = phone("usb-nameless");
            check(!TransportDevicePolicy.shouldHandoverToUsb(namelessUsb, wirelessPhone),
                  "nameless USB device must not steal active Wireless session");
            TMDevice curlyUsb = phone("usb-curly");
            setName.invoke(curlyUsb, "Luka\u2019s iPhone");
            check(TransportDevicePolicy.shouldHandoverToUsb(curlyUsb, wirelessPhone),
                  "same phone with curly apostrophe should hand over");
            TMDevice genericWireless = phone("bt:22:33:44:55:66:77");
            setName.invoke(genericWireless, "iPhone");
            TMDevice genericUsb = phone("usb-generic");
            setName.invoke(genericUsb, "iPhone");
            check(!TransportDevicePolicy.shouldHandoverToUsb(genericUsb, genericWireless),
                  "generic 'iPhone' name alone must not hand over across different transports");

            // 2) USB CarPlay = OFF + Wireless active -> charge-only: NEITHER activate NOR deactivate (no iPod)!
            CarPlaySettingsUi.selectUsbCarPlay(0);
            ready.invoke(listener, usbPhone);
            check(usbAct[0] == 1 && usbDeact[0] == 0,
                  "USB CarPlay=OFF over active Wireless triggered action: act=" + usbAct[0] + " deact=" + usbDeact[0]);

            // 3) USB CarPlay = OFF + IDLE -> charge-only: NEITHER activate NOR deactivate!
            put(activator, "activeDevice", TMDevice.INVALID);
            ready.invoke(listener, usbPhone);
            check(usbAct[0] == 1 && usbDeact[0] == 0,
                  "USB CarPlay=OFF while idle triggered action: act=" + usbAct[0] + " deact=" + usbDeact[0]);

            // 4) USB CarPlay = ON + IDLE -> normal wired activation!
            CarPlaySettingsUi.selectUsbCarPlay(1);
            ready.invoke(listener, usbPhone);
            check(usbAct[0] == 2 && usbDeact[0] == 0,
                  "USB CarPlay=ON while idle did not activate: act=" + usbAct[0] + " deact=" + usbDeact[0]);

            // 5) Second wireless phone while Wireless active -> stock deactivateDevice() preserved!
            put(activator, "activeDevice", wirelessPhone);
            ready.invoke(listener, wirelessPhone2);
            check(wl2Act[0] == 0 && wl2Deact[0] == 1,
                  "second wireless phone did not preserve stock First-Connected-Wins: act=" + wl2Act[0] + " deact=" + wl2Deact[0]);

            // 6) NewDeviceHMIHandler.readyForActivation suppresses USB popup when USB CarPlay = OFF!
            int[] popupAccepts = {0};
            NewDeviceHMIHandler nh = (NewDeviceHMIHandler)U.allocateInstance(NewDeviceHMIHandler.class);
            put(nh, "readyForActivation", proxy(de.audi.atip.utils.reactive.properties.Property.class, (n, a) -> {
                if (n.equals("accept")) popupAccepts[0]++;
                return null;
            }));
            CarPlaySettingsUi.selectUsbCarPlay(0);
            nh.readyForActivation(usbPhone);
            check(popupAccepts[0] == 0, "USB CarPlay=OFF did not suppress NewDeviceHMIHandler popup");
            nh.readyForActivation(wirelessPhone);
            check(popupAccepts[0] == 1, "USB CarPlay=OFF wrongly suppressed wireless NewDeviceHMIHandler popup");
            CarPlaySettingsUi.selectUsbCarPlay(1);
            nh.readyForActivation(usbPhone);
            check(popupAccepts[0] == 2, "USB CarPlay=ON suppressed wired NewDeviceHMIHandler popup");

            // 7) Known Wireless CarPlay phone in wireless_policy.conf suppresses the brief reboot
            //    "Do you want to activate CarPlay? Yes/No" popup, while unknown/denied phones still prompt
            //    and AutomaticDeviceActivator First-Connected-Wins stays intact!
            File policyFile = File.createTempFile("wireless_policy", ".conf");
            policyFile.deleteOnExit();
            FileOutputStream pf = new FileOutputStream(policyFile);
            try {
                pf.write(("version=1\nwireless=1\nusb=1\nauto=1\n"
                    + "last_used=bt:EF:BC:CD:4C:0F:84\n"
                    + "known=bt:EF:BC:CD:4C:0F:84\n"
                    + "known=bt:11:22:33:44:55:66\n"
                    + "known=bt:DE:AD:BE:EF:00:01\n"
                    + "denied=bt:DE:AD:BE:EF:00:01\n").getBytes("ISO-8859-1"));
            } finally {
                pf.close();
            }
            TransportDevicePolicy.setPolicyPathForTest(policyFile.getPath());
            try {
                // Verify exact stock SI DataProxy::addUniqueID (0x16EEF4) MD5 formula against
                // observed QEMU SI output: bt:06:05:04:03:02:01 -> a5a4358ba6a43cf5bc7716509402f262
                check("a5a4358ba6a43cf5bc7716509402f262".equals(
                          TransportDevicePolicy.siWirelessUniqueId("bt:06:05:04:03:02:01")),
                      "SI uniqueID MD5 formula mismatch against live SI output");
                String knownHash = TransportDevicePolicy.siWirelessUniqueId("bt:EF:BC:CD:4C:0F:84");
                String known2Hash = TransportDevicePolicy.siWirelessUniqueId("bt:11:22:33:44:55:66");
                String deniedHash = TransportDevicePolicy.siWirelessUniqueId("bt:DE:AD:BE:EF:00:01");
                String unknownHash = TransportDevicePolicy.siWirelessUniqueId("bt:99:88:77:66:55:44");
                check("db1d51dec0a611ff9893bf8c7fc7bfdd".equals(knownHash), "knownHash mismatch");
                check("7c94203e35f2a5000e1cdfb30b3f5d74".equals(known2Hash), "known2Hash mismatch");
                check("c4ff84664a9aa5fc5c1226b5dcf24adf".equals(deniedHash), "deniedHash mismatch");
                check("aa0cd065d1c64470b42b778c617f8703".equals(unknownHash), "unknownHash mismatch");

                // Persisted offline wireless phones loaded before UPSERT must still resolve as wireless
                // (so Connection Manager shows the Wi-Fi icon instead of falling back to USB).
                check(TransportDevicePolicy.isWirelessAddress(knownHash),
                      "persisted known wireless MD5 hash not recognized as wireless before UPSERT");
                check(TransportDevicePolicy.isWirelessAddress(deniedHash),
                      "persisted denied wireless MD5 hash not recognized as wireless before UPSERT");
                check(SmartphoneTransportIcons.resolveIconIndex(
                          "TMDeviceID [address=" + knownHash + ", smartphoneType=CARPLAY]")
                      == SmartphoneTransportIcons.ICON_WIFI,
                      "offline persisted wireless phone showed USB icon instead of Wi-Fi");

                CarPlaySettingsUi.selectWirelessCarPlay(1);
                TMDevice knownPhone = phone("bt:EF:BC:CD:4C:0F:84");
                TMDevice knownLower = phone("bt:ef:bc:cd:4c:0f:84");
                TMDevice knownHashedPhone = phone(knownHash);
                TMDevice known2HashedPhone = phone(known2Hash);
                TMDevice unknownPhone = phone("bt:99:88:77:66:55:44");
                TMDevice unknownHashedPhone = phone(unknownHash);
                TMDevice deniedPhone = phone("bt:DE:AD:BE:EF:00:01");
                TMDevice deniedHashedPhone = phone(deniedHash);
                // Register unknownHashedPhone as WLAN via DSI presentation (as real SI does)
                TransportDevicePolicy.presentation(new Device(91, "Guest iPhone", 2, unknownHash, 4));

                nh.readyForActivation(knownPhone);
                nh.readyForActivation(knownLower);
                nh.readyForActivation(knownHashedPhone);
                nh.readyForActivation(known2HashedPhone);
                check(popupAccepts[0] == 2, "known wireless phone (raw or SI MD5 hash) still flashed NewDeviceHMIHandler popup");

                nh.readyForActivation(unknownPhone);
                check(popupAccepts[0] == 3, "unknown wireless phone wrongly suppressed NewDeviceHMIHandler popup");

                nh.readyForActivation(unknownHashedPhone);
                check(popupAccepts[0] == 4, "unknown hashed wireless phone wrongly suppressed NewDeviceHMIHandler popup");

                nh.readyForActivation(deniedPhone);
                check(popupAccepts[0] == 5, "denied wireless phone wrongly suppressed NewDeviceHMIHandler popup");

                nh.readyForActivation(deniedHashedPhone);
                check(popupAccepts[0] == 6, "denied hashed wireless phone wrongly suppressed NewDeviceHMIHandler popup");

                // Wireless CarPlay = OFF does not suppress via known wireless list
                CarPlaySettingsUi.selectWirelessCarPlay(0);
                nh.readyForActivation(knownHashedPhone);
                check(popupAccepts[0] == 7, "wireless=0 wrongly suppressed popup via known list");
                CarPlaySettingsUi.selectWirelessCarPlay(1);

                // AutomaticDeviceActivator First-Connected-Wins is unaffected by known= roster!
                put(activator, "activeDevice", knownHashedPhone);
                ready.invoke(listener, wirelessPhone2);
                check(wl2Act[0] == 0 && wl2Deact[0] == 2,
                      "known wireless phone broke First-Connected-Wins in AutomaticDeviceActivator");
            } finally {
                TransportDevicePolicy.setPolicyPathForTest(null);
                CarPlaySettingsUi.selectWirelessCarPlay(1);
            }
        } finally {
            TransportDevicePolicy.setActiveDeviceForTest(null, false);
            CarPlaySettingsUi.selectUsbCarPlay(1);
        }
    }
    static void consentAndPersistence() throws Exception {
        Fixture f=new Fixture(phone("wireless-hash"));
        f.popup(Generics.newArrayList(new TMDevice[]{f.device}));
        check(f.remember()==1,"wireless popup not default remembered");
        f.disclaimer();
        check(f.device.userAcceptState()==TMDevice.UserAcceptState.INITIAL && f.activates==0,"discovery manufactured consent");
        f.press(true); // Actual unmodified stock Yes consumer and control jobs.
        TMDevice restored=persist(f.device);
        check(restored.isStoreUserAcceptState() && restored.wasDisclaimerPreviouslyAccepted(),"Yes not persisted");
        check(restored.userAcceptState()==TMDevice.UserAcceptState.DISCLAIMER_ACCEPTED && f.activates==1,"stock Yes did not activate");
        f.rediscover(restored);
        check(restored.userAcceptState()==TMDevice.UserAcceptState.DISCLAIMER_ACCEPTED,"stock rediscovery reset remembered consent");
        check(restored.getUniqueID().equals(f.device.getUniqueID()),"persistence changed identity");

        f=new Fixture(phone("wireless-hash")); f.disclaimer(); f.values.put(3200034,0); f.press(true);
        restored=persist(f.device); f.rediscover(restored);
        check(!restored.isStoreUserAcceptState() && restored.userAcceptState()==TMDevice.UserAcceptState.INITIAL,"ignored explicit uncheck");
        f=new Fixture(phone("wireless-hash")); f.disclaimer(); f.press(false);
        check(f.activates==0 && f.deactivates==1 && !f.device.wasDisclaimerPreviouslyAccepted(),"No accepted/activated phone");

        Fixture wired=new Fixture(phone("usb-hash")); wired.disclaimer();
        check(wired.remember()==0,"changed wired consent default");
        Fixture mixed=new Fixture(phone("wireless-hash"));
        mixed.popup(Generics.newArrayList(new TMDevice[]{mixed.device,phone("usb-hash")}));
        check(mixed.remember()==0,"changed mixed popup default");

        // When Wireless CarPlay is disabled, wireless popups do not pre-check Remember.
        CarPlaySettingsUi.selectWirelessCarPlay(0);
        try {
            Fixture noWireless=new Fixture(phone("wireless-hash"));
            noWireless.disclaimer();
            check(noWireless.remember()==0,"wireless_carplay=0 pre-checked wireless disclaimer");
            noWireless.popup(Generics.newArrayList(new TMDevice[]{noWireless.device}));
            check(noWireless.remember()==0,"wireless_carplay=0 pre-checked wireless popup");
        } finally {
            CarPlaySettingsUi.selectWirelessCarPlay(1);
        }
    }
    static IconController findIconCol5(AbstractWidget w) {
        if (w instanceof IconController && ((IconController)w).getModelColumn()==5) return (IconController)w;
        if (!(w instanceof AbstractWidgetController)) return null;
        AbstractWidgetController c=(AbstractWidgetController)w;
        for (int i=0;i<c.getChildrenSize();i++) { IconController f=findIconCol5(c.getChild(i)); if (f!=null) return f; }
        return null;
    }
    static void cMMainIconWidgetWiring() throws Exception {
        de.audi.atip.base.IFrameworkAccess fw = proxy(de.audi.atip.base.IFrameworkAccess.class, (n, a) -> {
            if (n.equals("getLogChannel")) return LOG;
            return null;
        });
        AbstractWidget.setFrameworkAccess(fw);

        Class bag1ItemFactory = Class.forName("de.audi.tghu.connectivity.hmi.evohigh.ConnectivityScreenBag1$1");
        Constructor ctor = bag1ItemFactory.getDeclaredConstructor();
        ctor.setAccessible(true);
        ListItemFactory stockFactory = (ListItemFactory)ctor.newInstance();

        // Build a minimal screen containing a ListController (model 2500435) using stock ConnectivityScreenBag1$1
        AbstractScreenWidget screen = (AbstractScreenWidget)U.allocateInstance(AbstractScreenWidget.class);
        put(AbstractWidgetController.class, screen, "children", new ArrayList());
        ListController listCtrl = (ListController)U.allocateInstance(ListController.class);
        put(AbstractWidgetController.class, listCtrl, "children", new ArrayList());
        listCtrl.setModelID(2500435);
        listCtrl.setItemFactory(stockFactory);

        final Object wirelessRow = new Object(), wiredRow = new Object(), btRow = new Object();
        IListWidgetDataAccess stockAccess = proxy(IListWidgetDataAccess.class, (n, a) -> {
            if (!n.equals("getCell")) return null;
            Object row = a[0]; int col = (Integer)a[1];
            if (row == wirelessRow) {
                if (col == 0) return IntegerListCell.create(4);
                if (col == 5) return IntegerListCell.create(7);
                if (col == 6) return TextListCell.create("TMDeviceID [address=bt:54:D4:A9:52:E2:F8, smartphoneType=CARPLAY]");
            } else if (row == wiredRow) {
                if (col == 0) return IntegerListCell.create(4);
                if (col == 5) return IntegerListCell.create(7);
                if (col == 6) return TextListCell.create("TMDeviceID [address=00008130-00112233, smartphoneType=CARPLAY]");
            } else if (row == btRow) {
                if (col == 0) return IntegerListCell.create(2);
                if (col == 5) return IntegerListCell.create(1);
                if (col == 6) return TextListCell.create("54:D4:A9:52:E2:F8");
            }
            return null;
        });
        put(ListController.class, listCtrl, "dataAccess", stockAccess);
        screen.add(listCtrl);

        SmartphoneTransportIcons.install(screen);

        // Verify recordSet 4 (smartphone) leading icon has bitmaps [312 (Wi-Fi), 936 (USB)]
        AbstractWidgetController spItem = listCtrl.getItemFactory().createListItem(4, null);
        IconController spIcon = findIconCol5(spItem);
        check(spIcon != null, "stock recordSet 4 missing col 5 IconController");
        check(spIcon.getBitmap(0) == 312, "recordSet 4 index 0 not Wi-Fi (312)");
        check(spIcon.getBitmap(1) == 936, "recordSet 4 index 1 not USB (936)");

        // Verify recordSet 2 (BT/WLAN) leading icon retains stock bitmaps untouched
        AbstractWidgetController btItem = listCtrl.getItemFactory().createListItem(2, null);
        IconController btIcon = findIconCol5(btItem);
        check(btIcon != null && btIcon.getBitmap(1) == 2500001 && btIcon.getBitmap(2) == 2500002,
              "mutated non-smartphone recordSet 2 icon bitmaps");

        // Verify data access maps col 5 -> 0 (Wi-Fi) / 1 (USB) for recordSet 4 only
        IListWidgetDataAccess wrapped = listCtrl.getDataAccess();
        check(((IntegerListCell)wrapped.getCell(wirelessRow, 5)).getValue() == 0, "wireless row not mapped to Wi-Fi index 0");
        check(((IntegerListCell)wrapped.getCell(wiredRow, 5)).getValue() == 1, "wired row not mapped to USB index 1");
        check(((IntegerListCell)wrapped.getCell(btRow, 5)).getValue() == 1, "BT row col 5 altered");
    }
    static void put(Class cls, Object obj, String name, Object value) throws Exception {
        Field field=cls.getDeclaredField(name); field.setAccessible(true); field.set(obj,value);
    }
    static boolean hasProperty(int[] props, int target) {
        if (props == null) return false;
        for (int i = 0; i < props.length; i++) if (props[i] == target) return true;
        return false;
    }
    static void attachedWirelessDelete() throws Exception {
        final int FOCUS_CONNECTED = -1364244452;
        Class comaCls = Class.forName("de.audi.app.connectivity.manager.contents.CoMaDeviceSmartphone");
        Class tmDevDtoCls = Class.forName("de.audi.atip.interapp.terminalmode.TerminalModeDevice");
        Constructor tmDtoCtor = tmDevDtoCls.getConstructor(
            new Class[]{ Object.class, String.class, int.class, boolean.class, boolean.class, boolean.class });
        Constructor comaCtor = comaCls.getConstructor(new Class[]{ tmDevDtoCls, String.class });
        Method getProps = comaCls.getDeclaredMethod("getProperties", new Class[0]);
        getProps.setAccessible(true);

        // Prepare temp wireless_policy.conf so 32-char MD5 resolves to bt: key
        File policyFile = File.createTempFile("tdp_delete", ".conf");
        policyFile.deleteOnExit();
        String btKey = "bt:54:D4:A9:52:E2:F8";
        try (FileOutputStream fos = new FileOutputStream(policyFile)) {
            fos.write(("version=1\nwireless=1\nusb=1\nauto=1\nknown=" + btKey + "\nlast_used=" + btKey + "\n").getBytes("ISO-8859-1"));
        }
        TransportDevicePolicy.setPolicyPathForTest(policyFile.getPath());
        String md5 = TransportDevicePolicy.siWirelessUniqueId(btKey);
        check(btKey.equals(TransportDevicePolicy.resolveWirelessBtKey(md5)),
              "resolveWirelessBtKey must map SI MD5 back to exact bt: key");

        // 1. CoMaDeviceSmartphone.getProperties(): attached+inactive wired stays CONNECTED (no Delete),
        //    attached+inactive wireless drops CONNECTED (shows Delete), attached+active wireless keeps CONNECTED
        Object wiredDto = tmDtoCtor.newInstance(new Object[]{ new Object(), "USB iPhone", new Integer(1), Boolean.FALSE, Boolean.TRUE, Boolean.TRUE });
        Object wiredCoMa = comaCtor.newInstance(new Object[]{ wiredDto, "TMDeviceID [address=00008130-00112233, smartphoneType=CARPLAY]" });
        Object wiredCell = getProps.invoke(wiredCoMa, new Object[0]);
        int[] wiredProps = (int[])wiredCell.getClass().getMethod("getProperties", new Class[0]).invoke(wiredCell, new Object[0]);
        check(hasProperty(wiredProps, FOCUS_CONNECTED), "inactive attached wired USB must keep FOCUS_CONNECTIVITY_IS_CONNECTED");

        Object wifiIdleDto = tmDtoCtor.newInstance(new Object[]{ new Object(), "WiFi iPhone", new Integer(1), Boolean.FALSE, Boolean.TRUE, Boolean.TRUE });
        Object wifiIdleCoMa = comaCtor.newInstance(new Object[]{ wifiIdleDto, "TMDeviceID [address=" + md5 + ", smartphoneType=CARPLAY]" });
        Object wifiIdleCell = getProps.invoke(wifiIdleCoMa, new Object[0]);
        int[] wifiIdleProps = (int[])wifiIdleCell.getClass().getMethod("getProperties", new Class[0]).invoke(wifiIdleCell, new Object[0]);
        check(!hasProperty(wifiIdleProps, FOCUS_CONNECTED), "inactive attached wireless CarPlay must omit FOCUS_CONNECTIVITY_IS_CONNECTED so MMI allows Delete");

        Object wifiActDto = tmDtoCtor.newInstance(new Object[]{ new Object(), "WiFi iPhone", new Integer(1), Boolean.TRUE, Boolean.TRUE, Boolean.TRUE });
        Object wifiActCoMa = comaCtor.newInstance(new Object[]{ wifiActDto, "TMDeviceID [address=" + md5 + ", smartphoneType=CARPLAY]" });
        Object wifiActCell = getProps.invoke(wifiActCoMa, new Object[0]);
        int[] wifiActProps = (int[])wifiActCell.getClass().getMethod("getProperties", new Class[0]).invoke(wifiActCell, new Object[0]);
        check(hasProperty(wifiActProps, FOCUS_CONNECTED), "active attached wireless CarPlay must keep FOCUS_CONNECTIVITY_IS_CONNECTED");

        // 2. ReadyForConnect#handleDelete(): wired & active wireless run stock path (no deleteMe);
        //    attached inactive wireless calls IDeviceControlToDeviceManager.deleteMe(control) & suppresses immediate re-popup
        String base = "de.audi.app.terminalmode.device.TMDeviceControl$SM";
        int[] deletes = { 0 };
        int[] notifies = { 0 };
        int[] readyEvents = { 0 };
        TMDeviceControl.IDeviceControlToDeviceManager devMgr = proxy(TMDeviceControl.IDeviceControlToDeviceManager.class, (n, a) -> {
            if (n.equals("deleteMe")) deletes[0]++;
            else if (n.equals("notifyAboutChange")) notifies[0]++;
            return null;
        });
        Object eventBus = proxy(Class.forName("de.audi.app.terminalmode.events.IEventBus"), (n, a) -> {
            if (n.equals("readyForActivation")) readyEvents[0]++;
            return null;
        });

        // Helper closure-less setup using loop over 3 test cases
        TMDevice wiredDev = phone("00008130-00112233");
        put(wiredDev, "connectionState", TMDevice.ConnectionState.ATTACHED);
        TMDevice wifiActiveDev = phone(md5);
        put(wifiActiveDev, "connectionState", TMDevice.ConnectionState.ACTIVE);
        TMDevice wifiIdleDev = phone(md5);
        put(wifiIdleDev, "connectionState", TMDevice.ConnectionState.ATTACHED);

        TMDevice[] devs = { wiredDev, wifiActiveDev, wifiIdleDev };
        int[] expectDeletes = { 0, 0, 1 };
        int[] expectNotifies = { 1, 2, 2 };
        for (int i = 0; i < devs.length; i++) {
            TMDeviceControl ctrl = (TMDeviceControl)U.allocateInstance(TMDeviceControl.class);
            put(ctrl, "tmDevice", devs[i]);
            put(ctrl, "deviceControlToDeviceManager", devMgr);
            put(ctrl, "eventBus", eventBus);
            Object sm = U.allocateInstance(Class.forName(base)); put(sm, "this$0", ctrl);
            Object bs = U.allocateInstance(Class.forName(base + "$BaseState")); put(bs, "this$1", sm);
            Object ds = U.allocateInstance(Class.forName(base + "$BaseState$DiscoveredState")); put(ds, "this$2", bs);
            Object rfc = U.allocateInstance(Class.forName(base + "$BaseState$DiscoveredState$ReadyForConnect"));
            put(rfc, "this$3", ds);
            Method hd = rfc.getClass().getDeclaredMethod("handleDelete", new Class[0]);
            hd.setAccessible(true);
            hd.invoke(rfc, new Object[0]);
            check(deletes[0] == expectDeletes[i], "unexpected deleteMe count at case " + i + ": " + deletes[0]);
            check(notifies[0] == expectNotifies[i], "unexpected notifyAboutChange count at case " + i + ": " + notifies[0]);
        }
        // Wait: isKnownWirelessAddress(md5) reloads policy file if force=true; write updated policy file
        // OR verify shouldIgnoreAutoActivation directly AND check tombstone/cache eviction before reload
        check(TransportDevicePolicy.shouldIgnoreNewDevicePopup(wifiIdleDev),
              "forgotten device should stay suppressed from immediate popup replay");
        check(TransportDevicePolicy.shouldIgnoreAutoActivation(wifiIdleDev),
              "forgotten device should stay suppressed from immediate auto-activation");
        try (FileOutputStream fos = new FileOutputStream(policyFile)) {
            fos.write("version=1\nwireless=1\nusb=1\nauto=1\n".getBytes("ISO-8859-1"));
        }
        check(!TransportDevicePolicy.isKnownWirelessAddress(md5),
              "forgotten device should not remain known once wireless_policy.conf drops it");
        TMDevice nullUidDev = (TMDevice) U.allocateInstance(TMDevice.class);
        TMDeviceControl nullUidCtrl = (TMDeviceControl) U.allocateInstance(TMDeviceControl.class);
        put(nullUidCtrl, "tmDevice", nullUidDev);
        check(!TransportDevicePolicy.interceptAttachedDelete(null, nullUidCtrl),
              "null UniqueID must be handled cleanly without NPE");
        TMDeviceID nullAddrId = (TMDeviceID) U.allocateInstance(TMDeviceID.class);
        put(nullAddrId, "smartphoneType", SmartphoneManager.SmartphoneType.CARPLAY);
        TMDevice nullAddrDev = new TMDevice(nullAddrId);
        TMDeviceControl nullAddrCtrl = (TMDeviceControl) U.allocateInstance(TMDeviceControl.class);
        put(nullAddrCtrl, "tmDevice", nullAddrDev);
        check(!TransportDevicePolicy.interceptAttachedDelete(null, nullAddrCtrl),
              "null MAC address must be handled cleanly without NPE");
        TransportDevicePolicy.setPolicyPathForTest(null);
        policyFile.delete();
    }
    /** Records message codes; never transitions, so the machine stays in its initial state. */
    static class RecordingState extends de.audi.atip.utils.statemachine.State {
        final List<Integer> codes;
        RecordingState(List<Integer> codes) { this.codes = codes; }
        public boolean processMessage(de.audi.atip.utils.statemachine.Message m) {
            codes.add(m.getCode()); return true;
        }
    }
    static final class ReadyForConnect extends RecordingState { ReadyForConnect(List<Integer> c) { super(c); } }
    static final class Connecting extends RecordingState { Connecting(List<Integer> c) { super(c); } }
    static final class Active extends RecordingState { Active(List<Integer> c) { super(c); } }
    static final class NotDiscoveredState extends RecordingState { NotDiscoveredState(List<Integer> c) { super(c); } }
    static final class CleaningUpAndDetaching extends RecordingState {
        final de.audi.atip.utils.statemachine.StateMachine owner;
        CleaningUpAndDetaching(List<Integer> c, de.audi.atip.utils.statemachine.StateMachine owner) {
            super(c); this.owner = owner;
        }
        public boolean processMessage(de.audi.atip.utils.statemachine.Message m) {
            codes.add(m.getCode());
            if (m.getCode() == 1) {
                try {
                    Method defer = de.audi.atip.utils.statemachine.StateMachine.class
                        .getDeclaredMethod("deferMessage", de.audi.atip.utils.statemachine.Message.class);
                    defer.setAccessible(true);
                    defer.invoke(owner, m);
                } catch (Exception e) { throw new RuntimeException(e); }
            }
            return true;
        }
    }
    /** Real stock StateMachine/SmImpl/Handler on a synchronous dispatcher. */
    static final class RecordingSm extends de.audi.atip.utils.statemachine.StateMachine {
        RecordingSm(de.audi.atip.utils.statemachine.State initial) {
            super("transport-test", LOG, proxy(IDispatcher.class, (n, a) -> {
                if (n.equals("execute") && a.length == 1) { ((Runnable)a[0]).run(); return null; }
                if (n.equals("isDispatchThread")) return true;
                throw new AssertionError("dispatcher " + n);
            }), code -> "msg" + code);
            addState(initial); setInitialState(initial); start();
        }
    }
    /** Models stock Connecting (defers MSG_DEVICE_NOT_DISCOVERED=4; transitions to ActivatingSubsystem on 5). */
    static final class ConnectingPoisonSm extends de.audi.atip.utils.statemachine.StateMachine {
        final List<Integer> activatingCodes = new ArrayList<>();
        final de.audi.atip.utils.statemachine.State connecting = new de.audi.atip.utils.statemachine.State() {
            public boolean processMessage(de.audi.atip.utils.statemachine.Message m) {
                if (m.getCode() == 4) { deferMessage(m); return true; }
                if (m.getCode() == 5) { transitionTo(activating); return true; }
                return true;
            }
        };
        final de.audi.atip.utils.statemachine.State activating = new de.audi.atip.utils.statemachine.State() {
            public boolean processMessage(de.audi.atip.utils.statemachine.Message m) {
                activatingCodes.add(m.getCode());
                return true;
            }
        };
        ConnectingPoisonSm() {
            super("connecting-poison-test", LOG, proxy(IDispatcher.class, (n, a) -> {
                if (n.equals("execute") && a.length == 1) { ((Runnable)a[0]).run(); return null; }
                if (n.equals("isDispatchThread")) return true;
                throw new AssertionError("dispatcher " + n);
            }), code -> "msg" + code);
            addState(connecting); addState(activating); setInitialState(connecting); start();
        }
    }
    /** carplay_logs-3: SI STARTED after HMI's 10 s ActivatingSubsystem timeout was dropped by stock
     *  ReadyForConnect, and a later tap hung 30 s in Connecting (SI ignores connectDevice for its
     *  active device). Drives the patched TMDeviceControl / ReadyForConnect bytecode. */
    static void dsiDesyncRecovery() throws Exception {
        List<Integer> codes = new ArrayList<>();
        RecordingSm sm = new RecordingSm(new ReadyForConnect(codes));
        check(TransportDevicePolicy.isReadyForConnectState(sm.getCurrentState()), "fixture not in ReadyForConnect");
        codes.clear();
        TMDeviceControl ctrl = (TMDeviceControl)U.allocateInstance(TMDeviceControl.class);
        put(ctrl, "tmDevice", phone("bt:54:D4:A9:52:E2:F8"));
        put(ctrl, "lc", LOG); put(ctrl, "logTag", "desync-test"); put(ctrl, "sm", sm);
        Method set = TMDeviceControl.class.getDeclaredMethod("setConnectionStateByDSIState", int.class);
        set.setAccessible(true);
        String base = "de.audi.app.terminalmode.device.TMDeviceControl$SM";
        Object outer = U.allocateInstance(Class.forName(base)); put(outer, "this$0", ctrl);
        Object bs = U.allocateInstance(Class.forName(base + "$BaseState")); put(bs, "this$1", outer);
        Object ds = U.allocateInstance(Class.forName(base + "$BaseState$DiscoveredState")); put(ds, "this$2", bs);
        Object rfc = U.allocateInstance(Class.forName(base + "$BaseState$DiscoveredState$ReadyForConnect"));
        put(rfc, "this$3", ds);
        Method activate = rfc.getClass().getDeclaredMethod("activate", new Class[0]);
        activate.setAccessible(true);

        set.invoke(ctrl, 2);
        check(codes.equals(Arrays.asList(5, 6)), "STARTED in ReadyForConnect must queue CONNECTED(5) before STARTED(6): " + codes);
        codes.clear();
        activate.invoke(rfc, new Object[0]);
        check(codes.equals(Arrays.asList(5, 6)), "activation over a live STARTED session must resume without Connecting: " + codes);
        codes.clear();
        set.invoke(ctrl, 1);
        check(codes.equals(Arrays.asList(5)), "CONNECTED stays stock: " + codes);
        codes.clear();
        activate.invoke(rfc, new Object[0]);
        check(codes.equals(Arrays.asList(5)), "activation over a live CONNECTED session must replay CONNECTED only: " + codes);
        codes.clear();
        set.invoke(ctrl, 0);
        check(codes.equals(Arrays.asList(8)), "DISCONNECTED stays stock: " + codes);
        check(!TransportDevicePolicy.interceptReadyActivate(ctrl), "no live SI session -> stock Connecting");
        set.invoke(ctrl, 2); codes.clear(); set.invoke(ctrl, 3);
        check(codes.equals(Arrays.asList(9)) && !TransportDevicePolicy.interceptReadyActivate(ctrl),
              "STOPPED must clear the live session: " + codes);

        List<Integer> activeCodes = new ArrayList<>();
        put(ctrl, "sm", new RecordingSm(new Active(activeCodes)));
        activeCodes.clear();
        set.invoke(ctrl, 2);
        check(activeCodes.equals(Arrays.asList(6)), "STARTED outside ReadyForConnect must stay stock: " + activeCodes);

        List<Integer> wiredCodes = new ArrayList<>();
        RecordingSm wiredSm = new RecordingSm(new ReadyForConnect(wiredCodes));
        wiredCodes.clear();
        TMDeviceControl wired = (TMDeviceControl)U.allocateInstance(TMDeviceControl.class);
        put(wired, "tmDevice", phone("00008130-00112233")); put(wired, "sm", wiredSm);
        set.invoke(wired, 2);
        check(wiredCodes.equals(Arrays.asList(6)) && !TransportDevicePolicy.interceptReadyActivate(wired),
              "wired USB CarPlay must keep stock DSI handling: " + wiredCodes);
    }

    /** 002.zip regression: Connecting.deviceNotDiscovered() defers code 4; stock DiscoveredState
     *  never clears it on deviceDiscovered(), so 1|CONNECTED -> ActivatingSubsystem replays stale
     *  code 4 into CleaningUpAndDetaching -> NotDiscoveredState while CarPlay streams live. */
    static void deferredDetachAndStuckStateRecovery() throws Exception {
        Method disc = TMDeviceControl.class.getDeclaredMethod("deviceDiscovered", PhysicalDevice.class);
        Method notDisc = TMDeviceControl.class.getDeclaredMethod("deviceIsNotDiscovered");
        Method set = TMDeviceControl.class.getDeclaredMethod("setConnectionStateByDSIState", int.class);
        disc.setAccessible(true); notDisc.setAccessible(true); set.setAccessible(true);

        PhysicalDevice wirelessPhys = new PhysicalDevice(
            new Device(2, "iPhone", 2, "bt:F0:F7:1A:10:A3:F4", 6), null);
        PhysicalDevice wiredPhys = new PhysicalDevice(
            new Device(3, "iPhone", 1, "00008130-00112233", 6), null);

        // 1. Exact 002.zip sequence: Connecting defers 4 -> deviceDiscovered(phys) disarms 4 ->
        //    1|CONNECTED transitions to ActivatingSubsystem with ZERO stale code 4 replay!
        ConnectingPoisonSm poison1 = new ConnectingPoisonSm();
        TMDeviceControl ctrl1 = (TMDeviceControl)U.allocateInstance(TMDeviceControl.class);
        put(ctrl1, "tmDevice", phone("bt:F0:F7:1A:10:A3:F4")); put(ctrl1, "sm", poison1);
        notDisc.invoke(ctrl1);
        check(poison1.hasMessages(4), "Connecting must defer MSG_DEVICE_NOT_DISCOVERED(4)");
        disc.invoke(ctrl1, wirelessPhys);
        check(!poison1.hasMessages(4), "deviceDiscovered must clear stale deferred code 4 for wireless");
        set.invoke(ctrl1, 1); // CONNECTED -> transitions to activating
        set.invoke(ctrl1, 2); // STARTED -> delivered to activating
        check(poison1.activatingCodes.equals(Arrays.asList(6)),
              "ActivatingSubsystem must receive STARTED(6) without stale detach(4): " + poison1.activatingCodes);

        // 2. Even if 1|CONNECTED arrives directly before deviceDiscovered(), observeDsiConnectionState
        //    clears deferred code 4 before Connecting -> ActivatingSubsystem transitions.
        ConnectingPoisonSm poison2 = new ConnectingPoisonSm();
        TMDeviceControl ctrl2 = (TMDeviceControl)U.allocateInstance(TMDeviceControl.class);
        put(ctrl2, "tmDevice", phone("bt:F0:F7:1A:10:A3:F4")); put(ctrl2, "sm", poison2);
        notDisc.invoke(ctrl2);
        check(poison2.hasMessages(4), "deferred 4 armed in Connecting");
        set.invoke(ctrl2, 1);
        set.invoke(ctrl2, 2);
        check(poison2.activatingCodes.equals(Arrays.asList(6)),
              "CONNECTED itself must disarm stale deferred code 4: " + poison2.activatingCodes);

        // 3. Wired USB keeps stock deferred behavior untouched.
        ConnectingPoisonSm wiredPoison = new ConnectingPoisonSm();
        TMDeviceControl wiredCtrl = (TMDeviceControl)U.allocateInstance(TMDeviceControl.class);
        put(wiredCtrl, "tmDevice", phone("00008130-00112233")); put(wiredCtrl, "sm", wiredPoison);
        notDisc.invoke(wiredCtrl);
        disc.invoke(wiredCtrl, wiredPhys);
        check(wiredPoison.hasMessages(4), "wired USB must preserve stock deferred code 4");

        // 4. Recovery when stuck in NotDiscoveredState: CONNECTED replays 16(phys)+5; STARTED replays 16(phys)+5+6.
        List<Integer> ndCodes = new ArrayList<>();
        RecordingSm ndSm = new RecordingSm(new NotDiscoveredState(ndCodes));
        TMDeviceControl ndCtrl = (TMDeviceControl)U.allocateInstance(TMDeviceControl.class);
        put(ndCtrl, "tmDevice", phone("bt:F0:F7:1A:10:A3:F4")); put(ndCtrl, "sm", ndSm);
        disc.invoke(ndCtrl, wirelessPhys);
        ndCodes.clear();
        set.invoke(ndCtrl, 1);
        check(ndCodes.equals(Arrays.asList(16, 5)),
              "CONNECTED in NotDiscoveredState must inject 16(debounced)+5: " + ndCodes);
        ndCodes.clear();
        set.invoke(ndCtrl, 2);
        check(ndCodes.equals(Arrays.asList(16, 5, 6)),
              "STARTED in NotDiscoveredState must inject 16(debounced)+5+6: " + ndCodes);

        // 5. Recovery when stuck in CleaningUpAndDetaching: queues deferred 1(phys) once (no dup on STARTED).
        List<Integer> cadCodes = new ArrayList<>();
        final CleaningUpAndDetaching[] cadHolder = new CleaningUpAndDetaching[1];
        de.audi.atip.utils.statemachine.StateMachine cadSm = new de.audi.atip.utils.statemachine.StateMachine(
            "cad-test", LOG, proxy(IDispatcher.class, (n, a) -> {
                if (n.equals("execute") && a.length == 1) { ((Runnable)a[0]).run(); return null; }
                if (n.equals("isDispatchThread")) return true;
                throw new AssertionError("dispatcher " + n);
            }), code -> "msg" + code) {{
                cadHolder[0] = new CleaningUpAndDetaching(cadCodes, this);
                addState(cadHolder[0]); setInitialState(cadHolder[0]); start();
            }};
        TMDeviceControl cadCtrl = (TMDeviceControl)U.allocateInstance(TMDeviceControl.class);
        put(cadCtrl, "tmDevice", phone("bt:F0:F7:1A:10:A3:F4")); put(cadCtrl, "sm", cadSm);
        TransportDevicePolicy.observeDeviceDiscovered(cadCtrl, cadSm, wirelessPhys);
        cadCodes.clear();
        set.invoke(cadCtrl, 1);
        check(cadCodes.equals(Arrays.asList(1, 5)) && cadSm.hasMessages(1),
              "CONNECTED in CleaningUpAndDetaching must queue deferred 1(phys): " + cadCodes);
        cadCodes.clear();
        set.invoke(cadCtrl, 2);
        check(cadCodes.equals(Arrays.asList(6)),
              "STARTED in CleaningUpAndDetaching must NOT duplicate already-deferred 1(phys): " + cadCodes);

        // 6. STARTED arriving while still in Connecting replays CONNECTED(5) before STARTED(6).
        List<Integer> connCodes = new ArrayList<>();
        RecordingSm connSm = new RecordingSm(new Connecting(connCodes));
        TMDeviceControl connCtrl = (TMDeviceControl)U.allocateInstance(TMDeviceControl.class);
        put(connCtrl, "tmDevice", phone("bt:F0:F7:1A:10:A3:F4")); put(connCtrl, "sm", connSm);
        connCodes.clear();
        set.invoke(connCtrl, 2);
        check(connCodes.equals(Arrays.asList(5, 6)),
              "STARTED in Connecting must replay CONNECTED(5) before STARTED(6): " + connCodes);
    }
    // Exercise the real listener, both stock reminder predicates (with WLC popup on/off),
    // live toggle re-evaluation, and inactive disconnect clearing without starting MMI services.
    static void phoneReminder() throws Exception {
        TransportDevicePolicy.resetReminderHookState();
        CarPlaySettingsUi.selectWiredReminderOnly(CarPlaySettingsUi.WIRED_REMINDER_ONLY_DEFAULT);
        check(CarPlaySettingsUi.isWiredReminderOnly(), "wired reminder filter must default to ON");

        // Explicitly seed transport records so this test does not depend on earlier test state.
        TransportDevicePolicy.presentation(new Device(101, "iPhone", 2, "usb-rem", 1));
        TransportDevicePolicy.presentation(new Device(102, "iPhone", 2, "wifi-rem", 2));

        Class<?> handlerClass = Class.forName("de.audi.app.wirelesscharging.core.ReminderPopupHandler");
        Object handler = U.allocateInstance(handlerClass);
        put(handler, "log", LOG);
        final boolean[] wlcPopupEnabled = { true };
        Class<?> wlcAppIface = Class.forName("de.audi.app.wirelesscharging.core.IWirelessChargingApplication");
        Object wlcApp = Proxy.newProxyInstance(wlcAppIface.getClassLoader(), new Class<?>[] { wlcAppIface },
            (p, m, a) -> "isWLCInfoPopupEnabled".equals(m.getName()) ? Boolean.valueOf(wlcPopupEnabled[0]) : null);
        put(handler, "wlcApp", wlcApp);
        // Skip the listener's separate extended-power update, which needs live PowerManager services.
        put(handler, "isPopupReminderShowing", true);
        Class<?> listenerClass = Class.forName(handlerClass.getName() + "$ReminderTMUpdateListener");
        Object listener = U.allocateInstance(listenerClass);
        put(listener, "this$0", handler);
        Method update = listenerClass.getDeclaredMethod("updateActiveDeviceState", TerminalModeDevice.class);
        Method sound = handlerClass.getDeclaredMethod("isSoundReminderRequired");
        Method popup = handlerClass.getDeclaredMethod("isPopupReminderRequired");
        update.setAccessible(true);
        sound.setAccessible(true);
        popup.setAccessible(true);

        int cp = TerminalModeDevice.CONN_METHOD_CARPLAY;
        Object usb = phone("usb-rem").getUniqueID();
        Object wifi = phone("wifi-rem").getUniqueID();
        TerminalModeDevice wireless = new TerminalModeDevice(wifi, "iPhone", cp, true, true, true);
        update.invoke(listener, new TerminalModeDevice(usb, "iPhone", cp, true, true, true));
        check((Boolean)sound.invoke(handler) && (Boolean)popup.invoke(handler), "USB sound+popup reminder lost");
        wlcPopupEnabled[0] = false;
        check((Boolean)sound.invoke(handler) && !(Boolean)popup.invoke(handler), "popup must honor stock WLC popup flag");
        wlcPopupEnabled[0] = true;

        update.invoke(listener, wireless);
        check(!(Boolean)sound.invoke(handler) && !(Boolean)popup.invoke(handler), "wireless alone triggered reminder while filter ON");
        check(wireless.isActive(), "wireless session changed outside the reminder");

        // Live toggle OFF while wireless CarPlay is already active must restore stock reminder immediately.
        CarPlaySettingsUi.selectWiredReminderOnly(0);
        check((Boolean)sound.invoke(handler) && (Boolean)popup.invoke(handler), "disabling wired-only filter must apply live");
        // Live toggle back ON suppresses wireless again immediately.
        CarPlaySettingsUi.selectWiredReminderOnly(1);
        check(!(Boolean)sound.invoke(handler) && !(Boolean)popup.invoke(handler), "re-enabling wired-only filter must apply live");

        // Independent sources (Phone Box, USB+BT, Android Auto, unknown token) keep stock behavior.
        put(handler, "chargingInfo", 4);
        check((Boolean)sound.invoke(handler) && (Boolean)popup.invoke(handler), "phone box reminder lost");
        put(handler, "chargingInfo", 0);
        put(handler, "isDeviceConnectedViaUsbAndBT", true);
        check((Boolean)sound.invoke(handler) && (Boolean)popup.invoke(handler), "independent USB+BT reminder lost");
        put(handler, "isDeviceConnectedViaUsbAndBT", false);
        update.invoke(listener, new TerminalModeDevice(wifi, "phone", TerminalModeDevice.CONN_METHOD_ANDROIDAUTO, true, true, true));
        check((Boolean)sound.invoke(handler), "non-CarPlay reminder lost");
        update.invoke(listener, new TerminalModeDevice(new Object(), "iPhone", cp, true, true, true));
        check((Boolean)sound.invoke(handler), "unknown transport must keep the stock reminder");

        // Inactive/disconnect clears tracked device so a later toggle OFF never replays a stale session.
        update.invoke(listener, new TerminalModeDevice(wifi, "iPhone", cp, false, true, true));
        check(!(Boolean)sound.invoke(handler), "inactive wireless left a stale reminder");
        CarPlaySettingsUi.selectWiredReminderOnly(0);
        check(!(Boolean)sound.invoke(handler), "toggle after disconnect must not replay stale wireless session");
        CarPlaySettingsUi.selectWiredReminderOnly(1);

        update.invoke(listener, new TerminalModeDevice(usb, "iPhone", cp, false, true, true));
        check(!(Boolean)sound.invoke(handler), "inactive USB left a stale reminder");

        // Forced-interleaving concurrency + EPS + wired-to-wireless handoff + stopService teardown:
        // Enable the real EPS path (isPopupReminderShowing = false) with a recording IPowerManager.
        final List<Integer> epsCalls = Collections.synchronizedList(new ArrayList<Integer>());
        Class<?> pwrIface = Class.forName("de.audi.atip.power.IPowerManager");
        Object pwrProxy = Proxy.newProxyInstance(pwrIface.getClassLoader(), new Class<?>[] { pwrIface },
            (p, m, a) -> {
                if ("setExtendedPowerState".equals(m.getName())) epsCalls.add((Integer)a[0]);
                return null;
            });
        put(handler, "pwrManager", pwrProxy);
        put(handler, "isPopupReminderShowing", false);
        CarPlaySettingsUi.selectWiredReminderOnly(1);
        epsCalls.clear();

        // 1) Wired-to-wireless handoff: wired -> EPS 160, wireless (filter ON) -> EPS 161,
        //    live toggle OFF -> EPS 160, live toggle ON -> EPS 161.
        update.invoke(listener, new TerminalModeDevice(usb, "iPhone", cp, true, true, true));
        check(epsCalls.equals(Arrays.asList(160)), "wired active must request EPS 160: " + epsCalls);
        update.invoke(listener, wireless);
        check(epsCalls.equals(Arrays.asList(160, 161)), "wireless handoff with filter ON must drop to EPS 161: " + epsCalls);
        CarPlaySettingsUi.selectWiredReminderOnly(0);
        check(epsCalls.equals(Arrays.asList(160, 161, 160)), "live toggle OFF must request EPS 160: " + epsCalls);
        CarPlaySettingsUi.selectWiredReminderOnly(1);
        check(epsCalls.equals(Arrays.asList(160, 161, 160, 161)), "live toggle ON must drop to EPS 161: " + epsCalls);

        // 2) Forced interleaving: pause refresh inside updateActiveDeviceState (at diagnostic isActive),
        //    launch concurrent disconnect on same listener, then release refresh. Because updateActiveDeviceState
        //    is ACC_SYNCHRONIZED and onWiredReminderPolicyChanged holds synchronized(listener), disconnect MUST
        //    run strictly AFTER the refresh completes and NEVER be resurrected by stale replay.
        final java.util.concurrent.CountDownLatch enteredRefresh = new java.util.concurrent.CountDownLatch(1);
        final java.util.concurrent.CountDownLatch allowRefreshFinish = new java.util.concurrent.CountDownLatch(1);
        final java.util.concurrent.atomic.AtomicBoolean armedLatch = new java.util.concurrent.atomic.AtomicBoolean(false);
        TerminalModeDevice latchedWireless = new TerminalModeDevice(wifi, "iPhone", cp, true, true, true) {
            public boolean isActive() {
                if (armedLatch.compareAndSet(true, false)) {
                    enteredRefresh.countDown();
                    try { allowRefreshFinish.await(5, java.util.concurrent.TimeUnit.SECONDS); }
                    catch (InterruptedException ie) { Thread.currentThread().interrupt(); }
                }
                return super.isActive();
            }
        };
        epsCalls.clear();
        update.invoke(listener, latchedWireless);
        check(epsCalls.equals(Arrays.asList(161)), "initial latched wireless active -> EPS 161: " + epsCalls);
        armedLatch.set(true);
        final Throwable[] threadErr = { null };
        Thread toggleThread = new Thread(() -> {
            try { CarPlaySettingsUi.selectWiredReminderOnly(0); }
            catch (Throwable t) { threadErr[0] = t; }
        });
        toggleThread.start();
        check(enteredRefresh.await(5, java.util.concurrent.TimeUnit.SECONDS), "refresh did not reach diagnostic isActive");
        final TerminalModeDevice inactiveWireless = new TerminalModeDevice(wifi, "iPhone", cp, false, true, true);
        final java.util.concurrent.atomic.AtomicBoolean disconnectDone = new java.util.concurrent.atomic.AtomicBoolean(false);
        Thread discThread = new Thread(() -> {
            try {
                update.invoke(listener, inactiveWireless);
                disconnectDone.set(true);
            } catch (Throwable t) { threadErr[0] = t; }
        });
        discThread.start();
        Thread.sleep(60);
        check(!disconnectDone.get(), "concurrent disconnect must wait on listener monitor while refresh is in progress");
        allowRefreshFinish.countDown();
        toggleThread.join(5000);
        discThread.join(5000);
        check(threadErr[0] == null, "concurrent thread failed: " + threadErr[0]);
        check(disconnectDone.get(), "disconnect did not complete");
        check(!((Boolean)get(handler, "isTerminalModeActive")).booleanValue(),
            "stale refresh resurrected isTerminalModeActive after concurrent disconnect!");
        check(epsCalls.size() == 3 && epsCalls.get(2).intValue() == 161,
            "final EPS after concurrent toggle+disconnect must be 161 (disabled), got " + epsCalls);

        // 3) Teardown via WirelessChargingServiceProvider.stopService() invalidates the tracked listener
        //    so a subsequent policy toggle cannot invoke updateActiveDeviceState on a stopped handler.
        CarPlaySettingsUi.selectWiredReminderOnly(1);
        epsCalls.clear();
        update.invoke(listener, wireless);
        check(epsCalls.equals(Arrays.asList(161)), "re-seeded active wireless -> EPS 161");
        Class<?> spCls = Class.forName("de.audi.app.wirelesscharging.core.WirelessChargingServiceProvider");
        Object sp = U.allocateInstance(spCls);
        put(sp, "logChannel", LOG);
        put(sp, "service", listener);
        Method stopSvc = spCls.getDeclaredMethod("stopService");
        stopSvc.setAccessible(true);
        stopSvc.invoke(sp);
        epsCalls.clear();
        CarPlaySettingsUi.selectWiredReminderOnly(0);
        check(epsCalls.isEmpty() && !((Boolean)get(handler, "isTerminalModeActive")).booleanValue(),
            "toggle after stopService() must NOT replay on a torn-down listener: " + epsCalls);
        // A late OSGi callback captured before unregister() must exit before writing isTerminalModeActive
        // or calling setExtendedPowerState (with filter either ON or OFF), and must NOT re-register the listener.
        CarPlaySettingsUi.selectWiredReminderOnly(1);
        epsCalls.clear();
        update.invoke(listener, wireless);
        check(epsCalls.isEmpty() && !((Boolean)get(handler, "isTerminalModeActive")).booleanValue(),
            "late callback after stopService() with filter ON must not write state or EPS: " + epsCalls);
        CarPlaySettingsUi.selectWiredReminderOnly(0);
        check(epsCalls.isEmpty() && !((Boolean)get(handler, "isTerminalModeActive")).booleanValue(),
            "toggle after late callback must NOT replay on stopped handler: " + epsCalls);
        update.invoke(listener, wireless);
        check(epsCalls.isEmpty() && !((Boolean)get(handler, "isTerminalModeActive")).booleanValue(),
            "late callback after stopService() with filter OFF must not write state or request EPS 160: " + epsCalls);
        // Stopping many additional listeners must never evict the original still-referenced stopped listener.
        List<Object> extraListeners = new ArrayList<Object>();
        for (int i = 0; i < 16; i++) {
            Object extraListener = U.allocateInstance(listenerClass);
            put(extraListener, "this$0", handler);
            extraListeners.add(extraListener);
            put(sp, "service", extraListener);
            stopSvc.invoke(sp);
        }
        update.invoke(listener, wireless);
        check(epsCalls.isEmpty() && !((Boolean)get(handler, "isTerminalModeActive")).booleanValue(),
            "original stopped listener must never be evicted after >8 other stops: " + epsCalls);
        CarPlaySettingsUi.selectWiredReminderOnly(1);
        TransportDevicePolicy.resetReminderHookState();
    }

    private static void forgottenTombstonesPrunedAndBounded() throws Exception {
        java.lang.reflect.Field fMap = TransportDevicePolicy.class.getDeclaredField("forgottenTombstones");
        fMap.setAccessible(true);
        java.util.Hashtable map = (java.util.Hashtable) fMap.get(null);
        java.lang.reflect.Method mMark = TransportDevicePolicy.class.getDeclaredMethod(
            "markForgotten", new Class[]{ String.class, String.class });
        mMark.setAccessible(true);
        map.clear();
        long expiredTs = System.currentTimeMillis() - 1000L;
        for (int i = 0; i < 80; i++) {
            map.put("expired_" + i, new Long(expiredTs));
        }
        mMark.invoke(null, new Object[]{ "fresh_addr", null });
        check(map.size() == 1 && map.containsKey("fresh_addr"),
            "markForgotten must prune all expired tombstones, size=" + map.size());
        for (int i = 0; i < 100; i++) {
            mMark.invoke(null, new Object[]{ "burst_" + i, "bt:00:11:22:33:44:" + (i < 10 ? "0" : "") + (i % 100) });
        }
        check(map.size() <= 64, "forgottenTombstones must stay bounded <= 64, got " + map.size());
        check(map.containsKey("burst_99") && map.containsKey("bt:00:11:22:33:44:99"),
            "newest forgotten aliases must survive cap eviction");
        map.clear();
    }

    public static void main(String[] args) throws Exception {
        presentationAndStockOwnership(); phoneReminder(); usbHandoverAndChargeOnly(); consentAndPersistence(); cMMainIconWidgetWiring(); attachedWirelessDelete();
        dsiDesyncRecovery();
        deferredDetachAndStuckStateRecovery();
        forgottenTombstonesPrunedAndBounded();
        System.out.println("TransportDevicePolicyTest: icons, USB handover/charge-only, zero-iPod guard, separate IDs, explicit Yes/No, persistence, rediscovery, inactive WiFi delete, DSI STARTED/activation, deferred-detach recovery & bounded tombstones PASS");
    }
}
