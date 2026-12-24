import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.telephony.GatedPhoneListener;
import com.luka.carplay.telephony.GatedPhoneService;
import de.audi.atip.interapp.combi.bap.phone.CombiBAPServicePhone;
import de.audi.atip.interapp.combi.bap.phone.CombiBAPServicePhoneListener;
import de.audi.atip.interapp.combi.bap.phone.data.CombiBAPCallInfo;
import de.audi.atip.interapp.combi.bap.phone.data.CombiBAPCallStackEntry;
import de.audi.atip.interapp.combi.bap.phone.data.CombiBAPCallState;
import de.audi.atip.interapp.combi.bap.phone.data.CombiBAPFavoriteNumberEntry;
import de.audi.atip.interapp.combi.bap.phone.data.FsgSetup;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;

/** Exercise GatedPhoneService cluster call states and paired phone-key suppression. */
public final class GatedPhoneCallTest {
    private static CombiBAPCallState[] lastStates;
    private static CombiBAPCallInfo[] lastInfos;
    private static CombiBAPCallStackEntry[] lastRecents;
    private static CombiBAPFavoriteNumberEntry[] lastFavorites;
    private static boolean[] lastSupport;
    private static int lastDisconnectReason = -1;

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static CarplayBus.Data busData(String text) throws Exception {
        byte[] b = text.getBytes("UTF-8");
        return CarplayBus.parseText(b, b.length);
    }

    public static void main(String[] args) throws Exception {
        CombiBAPServicePhone real = (CombiBAPServicePhone) Proxy.newProxyInstance(
            CombiBAPServicePhone.class.getClassLoader(),
            new Class[] { CombiBAPServicePhone.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method method, Object[] params) {
                    String m = method.getName();
                    if ("updateCallStates".equals(m) && params != null && params.length > 0) {
                        lastStates = (CombiBAPCallState[]) params[0];
                    } else if ("updateCallInfo".equals(m) && params != null && params.length > 0) {
                        lastInfos = (CombiBAPCallInfo[]) params[0];
                    } else if ("updateCombinedNumbers".equals(m) && params != null && params.length > 0) {
                        lastRecents = (CombiBAPCallStackEntry[]) params[0];
                    } else if ("updateFavoriteList".equals(m) && params != null && params.length > 0) {
                        lastFavorites = (CombiBAPFavoriteNumberEntry[]) params[0];
                    } else if ("updateMobileServiceSupport".equals(m) && params != null && params.length > 0) {
                        lastSupport = (boolean[]) params[0];
                    } else if ("updateDisconnectReason".equals(m) && params != null && params.length > 0) {
                        lastDisconnectReason = ((Integer) params[0]).intValue();
                    }
                    return null;
                }
            });

        GatedPhoneService svc = new GatedPhoneService(real);
        Method setBusCalls = GatedPhoneService.class.getDeclaredMethod("setBusCalls", CarplayBus.Data.class);
        setBusCalls.setAccessible(true);
        Method setLists = GatedPhoneService.class.getDeclaredMethod("setLists", CarplayBus.Data.class);
        setLists.setAccessible(true);

        /* Gate on (MCT_APPLE_LINK = 5 -> HFP = 3 on VC). */
        svc.updateFsgSetup(new FsgSetup.Builder().setMobileConnectionType(5).build());

        /* Incoming ringing call: DSI_CONNECTING (3) + DSI_INCOMING (0) -> BAP_RINGING (1) + AcceptCall. */
        setBusCalls.invoke(svc, busData(
            "c.n:i:1\nc.0.id:s:call-1\nc.0.num:s:+15551\nc.0.name:s:Alice\nc.0.st:i:3\nc.0.dir:i:0\n"));
        check(lastStates != null && lastStates[0] != null, "incoming slot 0 published");
        check(lastStates[0].getCallState() == 1, "ringing must be BAP_RINGING(1), got " + lastStates[0].getCallState());
        check(lastStates[0].isCallOptionAcceptCallEnabled(), "ringing must enable AcceptCall");
        check(GatedPhoneService.hasActiveCalls(), "hasActiveCalls true while ringing");

        /* Pressed while ringing is dropped; even if the call ends before release, the paired release is dropped. */
        check(GatedPhoneService.dropStockPhoneKey(20, 0), "FLASH press dropped during ringing call");
        setBusCalls.invoke(svc, busData("c.n:i:0\n"));
        check(!GatedPhoneService.hasActiveCalls(), "hasActiveCalls false after disconnect");
        check(GatedPhoneService.dropStockPhoneKey(20, 1), "paired FLASH release dropped after call end");
        check(!GatedPhoneService.dropStockPhoneKey(20, 1), "unpaired FLASH release passes when idle");
        check(!GatedPhoneService.dropStockPhoneKey(20, 0), "FLASH press passes when idle (opens recents)");

        /* Outgoing dialing call: DSI_CONNECTING (3) + DSI_OUTGOING (1) -> BAP_DIALING (3), no AcceptCall. */
        setBusCalls.invoke(svc, busData(
            "c.n:i:1\nc.0.id:s:call-2\nc.0.num:s:+15552\nc.0.name:s:\nc.0.st:i:3\nc.0.dir:i:1\n"));
        check(lastStates[0].getCallState() == 3, "dialing must be BAP_DIALING(3), got " + lastStates[0].getCallState());
        check(!lastStates[0].isCallOptionAcceptCallEnabled(), "dialing must not enable AcceptCall");

        /* Gate all remaining passthrough listener actions while CarPlay gate is active. */
        final int[] listenerCalls = new int[1];
        CombiBAPServicePhoneListener realListener = (CombiBAPServicePhoneListener) Proxy.newProxyInstance(
            CombiBAPServicePhoneListener.class.getClassLoader(),
            new Class[] { CombiBAPServicePhoneListener.class },
            new InvocationHandler() {
                public Object invoke(Object proxy, Method method, Object[] params) {
                    listenerCalls[0]++;
                    return null;
                }
            });
        CombiBAPServicePhoneListener gatedListener = GatedPhoneListener.wrap(realListener);
        invokePassthroughActions(gatedListener);
        check(listenerCalls[0] == 0, "gated listener must block passthrough actions while gate is on, got " + listenerCalls[0]);

        /* Clean gate-off: passthrough actions resume reaching real listener. */
        setBusCalls.invoke(svc, busData("c.n:i:0\n"));
        svc.updateFsgSetup(new FsgSetup.Builder().setMobileConnectionType(0).build());
        invokePassthroughActions(gatedListener);
        check(listenerCalls[0] == 10, "ungated listener must forward all 10 passthrough actions, got " + listenerCalls[0]);

        /* P2: MobileServiceSupport bits, real numberType + occ in lists, CallInfo.category,
         * DisconnectReason (FctID 25, callState=4), Conference/Emergency CallType (4..8), extended CallState (4,6,7,8). */
        svc.updateFsgSetup(new FsgSetup.Builder().setMobileConnectionType(5).build());
        check(lastSupport != null
                && lastSupport[CombiBAPServicePhone.MOBILE_SERVICE_SUPPORT_DISCONNECT_REASON]
                && lastSupport[CombiBAPServicePhone.MOBILE_SERVICE_SUPPORT_MP_SWAP]
                && lastSupport[CombiBAPServicePhone.MOBILE_SERVICE_SUPPORT_MP_CALL_HOLD_ACCEPT_WAITING_CALL]
                && lastSupport[CombiBAPServicePhone.MOBILE_SERVICE_SUPPORT_MP_RELEASE_ACTIVE_CALL_ACCEPT_WAITING_CALL],
              "MobileServiceSupport must enable DisconnectReason and supported MP options");

        setLists.invoke(svc, busData(
            "r.n:i:2\nr.0.a:s:+15551001\nr.0.b:s:Bob\nr.0.lbl:s:home\nr.0.type:i:3\nr.0.occ:i:4\n"
            + "r.1.a:s:+15551002\nr.1.b:s:Carol\nr.1.lbl:s:other\nr.1.type:i:2\nr.1.occ:i:1\n"
            + "f.n:i:2\nf.0.a:s:+15552001\nf.0.b:s:Dave\nf.0.lbl:s:work\n"
            + "f.1.a:s:+15552002\nf.1.b:s:Eve\nf.1.lbl:s:mobile\n"));
        check(lastRecents != null && lastRecents.length == 2, "recents published");
        check(lastRecents[0].getNumberType() == 4, "recent home -> numberType 4, got " + lastRecents[0].getNumberType());
        check(lastRecents[0].getCallStackEntry().getAdbPhoneDataCount() == 4, "recent occ=4 forwarded");
        check(lastRecents[1].getNumberType() == 1, "recent other -> numberType 1, got " + lastRecents[1].getNumberType());
        check(lastFavorites != null && lastFavorites.length == 2, "favorites published");
        check(lastFavorites[0].getNumberType() == 3, "favorite work -> numberType 3, got " + lastFavorites[0].getNumberType());
        check(lastFavorites[1].getNumberType() == 2, "favorite mobile -> numberType 2, got " + lastFavorites[1].getNumberType());

        /* CallInfo.category from label + Conference CallType (5) + extended CallState (6, 8) + MP waiting call options. */
        setBusCalls.invoke(svc, busData(
            "c.n:i:2\n"
            + "c.0.id:s:c0\nc.0.num:s:+15552002\nc.0.name:s:Eve\nc.0.st:i:1\nc.0.dir:i:1\nc.0.conf:i:1\nc.0.bap_st:i:6\n"
            + "c.1.id:s:c1\nc.1.num:s:+15553000\nc.1.name:s:Frank\nc.1.st:i:3\nc.1.dir:i:0\nc.1.lbl:s:work\n"));
        check(lastStates[0].getCallState() == 6 && lastStates[0].getCallType() == 5,
              "slot 0 must be extended CallState 6 and Conference CallType 5");
        check(lastInfos[0].getCategory() == 2 && lastInfos[0].getTelCallType() == 5,
              "slot 0 category=2 (from favorites lookup) and callType=5");
        check(lastInfos[1].getCategory() == 3, "slot 1 category=3 (work from c.1.lbl)");
        check(lastStates[1].isCallOptionMPCallHoldAcceptWaitingCallEnabled()
                && lastStates[1].isCallOptionMPReleaseActiceCallAcceptWaitingCallEnabled(),
              "waiting call with active call must enable MP hold/release+accept options");

        /* Emergency CallType (4) + DisconnectReason (FctID 25, callState=4). */
        setBusCalls.invoke(svc, busData(
            "c.n:i:1\nc.0.id:s:emg\nc.0.num:s:911\nc.0.name:s:\nc.0.st:i:1\nc.0.dir:i:1\n"));
        check(lastStates[0].getCallType() == 4 && lastInfos[0].getTelCallType() == 4,
              "911 must use Emergency CallType 4");
        lastDisconnectReason = -1;
        setBusCalls.invoke(svc, busData("c.n:i:0\ndisc_reason:i:1\n"));
        check(lastDisconnectReason == 10, "iAP2 DisconnectReason 1 (Declined) must map to BAP 10 (CALL_REJECT), got " + lastDisconnectReason);
        check(lastStates[0] != null && lastStates[0].getCallState() == 4,
              "disconnect with reason must emit callState=4 (DISCONNECTING)");

        setBusCalls.invoke(svc, busData(
            "c.n:i:1\nc.0.id:s:emg2\nc.0.num:s:911\nc.0.name:s:\nc.0.st:i:1\nc.0.dir:i:1\n"));
        lastDisconnectReason = -1;
        setBusCalls.invoke(svc, busData("c.n:i:0\ndisc_reason:i:2\n"));
        check(lastDisconnectReason == 7, "iAP2 DisconnectReason 2 (Failed) must map to BAP 7 (NETWORK_FAILURE), got " + lastDisconnectReason);

        /* CallStartTime packs hours in 4 bits (hours & 15): 15:59:59 is exact max, >15:59:59 saturates. */
        Method elapsed = GatedPhoneService.class.getDeclaredMethod("elapsed", new Class[]{ Long.TYPE });
        elapsed.setAccessible(true);
        de.audi.atip.interapp.combi.bap.phone.data.CallStartTime exactMax =
            (de.audi.atip.interapp.combi.bap.phone.data.CallStartTime) elapsed.invoke(null, new Object[]{ new Long((15L * 3600L + 59L * 60L + 59L) * 1000L) });
        check(exactMax.getHours() == 15 && exactMax.getMinutes() == 59 && exactMax.getSeconds() == 59,
              "CallStartTime exact max must be 15:59:59, got " + exactMax);
        de.audi.atip.interapp.combi.bap.phone.data.CallStartTime overOne =
            (de.audi.atip.interapp.combi.bap.phone.data.CallStartTime) elapsed.invoke(null, new Object[]{ new Long(16L * 3600L * 1000L) });
        check(overOne.getHours() == 15 && overOne.getMinutes() == 59 && overOne.getSeconds() == 59,
              "CallStartTime 16:00:00 must saturate at 15:59:59, got " + overOne);
        de.audi.atip.interapp.combi.bap.phone.data.CallStartTime sat =
            (de.audi.atip.interapp.combi.bap.phone.data.CallStartTime) elapsed.invoke(null, new Object[]{ new Long(20L * 3600L * 1000L) });
        check(sat.getHours() == 15 && sat.getMinutes() == 59 && sat.getSeconds() == 59,
              "CallStartTime must saturate at 15:59:59, got " + sat);

        System.out.println("GatedPhoneCallTest: BAP_RINGING/BAP_DIALING, paired FLASH drop, GatedPhoneListener gate, CallStartTime saturation and P2 BAP enhancements PASS");
    }

    private static void invokePassthroughActions(CombiBAPServicePhoneListener l) {
        l.dialService(1);
        l.confirmEmergencyCall(true);
        l.releaseActiveCallAcceptWaitingCall();
        l.callHoldAcceptWaitingCall();
        l.releaseAllCallsAcceptWaitingCall();
        l.setWaitingCallOnHold();
        l.joinCalls();
        l.splitCall(1);
        l.setRingToneMuteState(true);
        l.setAutomaticRedialActive(true);
    }
}
