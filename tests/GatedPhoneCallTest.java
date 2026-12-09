import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.telephony.GatedPhoneListener;
import com.luka.carplay.telephony.GatedPhoneService;
import de.audi.atip.interapp.combi.bap.phone.CombiBAPServicePhone;
import de.audi.atip.interapp.combi.bap.phone.CombiBAPServicePhoneListener;
import de.audi.atip.interapp.combi.bap.phone.data.CombiBAPCallState;
import de.audi.atip.interapp.combi.bap.phone.data.FsgSetup;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;

/** Exercise GatedPhoneService cluster call states and paired phone-key suppression. */
public final class GatedPhoneCallTest {
    private static CombiBAPCallState[] lastStates;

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
                    if ("updateCallStates".equals(method.getName()) && params != null && params.length > 0) {
                        lastStates = (CombiBAPCallState[]) params[0];
                    }
                    return null;
                }
            });

        GatedPhoneService svc = new GatedPhoneService(real);
        Method setBusCalls = GatedPhoneService.class.getDeclaredMethod("setBusCalls", CarplayBus.Data.class);
        setBusCalls.setAccessible(true);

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
        System.out.println("GatedPhoneCallTest: BAP_RINGING/BAP_DIALING, paired FLASH drop, and GatedPhoneListener gate PASS");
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
