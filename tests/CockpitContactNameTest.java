package com.luka.carplay.telephony;

import com.luka.carplay.bus.CarplayBus;
import de.audi.atip.interapp.combi.bap.phone.CombiBAPServicePhone;
import de.audi.atip.interapp.combi.bap.phone.data.CombiBAPCallInfo;
import de.audi.atip.interapp.combi.bap.phone.data.CombiBAPCallStackEntry;
import de.audi.atip.interapp.combi.bap.phone.data.CombiBAPFavoriteNumberEntry;
import de.audi.atip.interapp.combi.bap.phone.data.FsgSetup;
import de.vw.mib.bap.datatypes.BAPString;
import de.vw.mib.bap.stream.ByteArrayStream;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.Arrays;
import org.dsi.ifc.carplay.CallState;

public final class CockpitContactNameTest {
    private static void equal(Object expected, Object actual) {
        if (!expected.equals(actual)) throw new AssertionError("Unexpected cockpit label or dial target");
    }

    private static void wireName(BAPString field, String label, String expected) throws Exception {
        ByteArrayStream stream = new ByteArrayStream();
        // US/EU and CN have different return types for the same setter.
        BAPString.class.getMethod("setContent", String.class).invoke(field, label);
        field.serialize(stream);
        byte[] wire = stream.toByteArray();
        byte[] payload = expected.getBytes("UTF-8");
        if ((wire[0] & 255) != payload.length ||
            !Arrays.equals(payload, Arrays.copyOfRange(wire, 1, wire.length)))
            throw new AssertionError("Unexpected stock BAP name bytes");
    }

    private static void setSamRows(Method lists, GatedPhoneService service, String recentId, String favoriteId)
            throws Exception {
        String recent = "r.n:n:1\nr.0.a:s:" + recentId + "\nr.0.b:s:Sam🌹\n";
        String favorite = favoriteId == null ? "f.n:n:0\n"
            : "f.n:n:1\nf.0.a:s:" + favoriteId + "\nf.0.b:s:Sam🌷\n";
        byte[] frame = (recent + favorite).getBytes("UTF-8");
        lists.invoke(service, CarplayBus.parseText(frame, frame.length));
    }

    private static void samePersonRows(Method lists, GatedPhoneService service, String recentId,
                                       String favoriteId) throws Exception {
        byte[] frame = ("r.n:n:1\nr.0.a:s:" + recentId + "\nr.0.b:s:Sam\n"
            + "f.n:n:1\nf.0.a:s:" + favoriteId + "\nf.0.b:s:Sam\n").getBytes("UTF-8");
        lists.invoke(service, CarplayBus.parseText(frame, frame.length));
    }

    private static void checkSamDial(String[] dialed, int[] dialResult, String expected) {
        dialed[0] = "";
        dialResult[0] = -1;
        GatedPhoneService.onVcAction(GatedPhoneService.ACT_DIAL, "", "Sam");
        equal(expected, dialed[0]);
        equal(expected.length() == 0 ? 1 : 0, dialResult[0]);
    }

    public static void main(String[] args) throws Exception {
        final CombiBAPCallStackEntry[][] recents = {null};
        final CombiBAPFavoriteNumberEntry[][] favorites = {null};
        final CombiBAPCallInfo[][] calls = {null};
        final String[] dialed = {""};
        final int[] dialResult = {-1};
        CombiBAPServicePhone stock = (CombiBAPServicePhone) Proxy.newProxyInstance(
            CockpitContactNameTest.class.getClassLoader(), new Class[]{CombiBAPServicePhone.class},
            (p, method, values) -> {
                if (method.getName().equals("updateCombinedNumbers")) recents[0] = (CombiBAPCallStackEntry[]) values[0];
                if (method.getName().equals("updateFavoriteList")) favorites[0] = (CombiBAPFavoriteNumberEntry[]) values[0];
                if (method.getName().equals("updateCallInfo")) calls[0] = (CombiBAPCallInfo[]) values[0];
                if (method.getName().equals("dialNumberResult")) dialResult[0] = ((Integer) values[0]).intValue();
                return null;
            });
        GatedPhoneService service = new GatedPhoneService(stock);
        service.updateFsgSetup(new FsgSetup.Builder().setMobileConnectionType(5).build());
        Method lists = GatedPhoneService.class.getDeclaredMethod("setLists", CarplayBus.Data.class);
        lists.setAccessible(true);
        byte[] frame = ("r.n:n:3\nr.0.a:s:100\nr.0.b:s: Ana\u2764\ufe0f \n"
            + "r.1.a:s:101\nr.1.b:s:👩🏽‍⚕️🇷🇴✌🏽❤‍🔥\n"
            + "r.2.a:s:102\nr.2.b:s: Ana \n"
            + "f.n:n:2\nf.0.a:s:200\nf.0.b:s:#️⃣☝🏽👁‍🗨\n"
            + "f.1.a:s:201\nf.1.b:s:  Éva  🇷🇴  Иван  \n").getBytes("UTF-8");
        lists.invoke(service, CarplayBus.parseText(frame, frame.length));
        equal("Ana", recents[0][0].getPbName());
        equal("", recents[0][1].getPbName());
        equal("101", recents[0][1].getTelNumber());
        equal("200", favorites[0][0].getName());
        equal("Éva Иван", favorites[0][1].getName());
        wireName(new BAPString(100), recents[0][0].getPbName(), "Ana");
        wireName(new BAPString(100), favorites[0][1].getName(), "Éva Иван");

        GatedPhoneService.setCommands(number -> dialed[0] = number);
        GatedPhoneService.onVcAction(GatedPhoneService.ACT_DIAL, "", "Ana");
        equal("", dialed[0]);
        equal(1, dialResult[0]);
        GatedPhoneService.onVcAction(GatedPhoneService.ACT_DIAL, "102", "Ana");
        equal("102", dialed[0]);
        equal(0, dialResult[0]);

        setSamRows(lists, service, "facetime-sam", "5550102");
        equal("Sam", recents[0][0].getPbName());
        equal("Sam", favorites[0][0].getName());
        checkSamDial(dialed, dialResult, "");

        setSamRows(lists, service, "facetime-sam-5550102", "5550102");
        equal("Sam", recents[0][0].getPbName());
        equal("Sam", favorites[0][0].getName());
        checkSamDial(dialed, dialResult, "");

        setSamRows(lists, service, "5550102", "facetime-sam-5550102");
        checkSamDial(dialed, dialResult, "");
        setSamRows(lists, service, "5550102,1", null);
        checkSamDial(dialed, dialResult, "");
        setSamRows(lists, service, "+()-. *#", null);
        checkSamDial(dialed, dialResult, "");
        setSamRows(lists, service, "+1 (555).010-2*#", null);
        checkSamDial(dialed, dialResult, "+15550102*#");
        setSamRows(lists, service, "(555) 0102", "555-0102");
        checkSamDial(dialed, dialResult, "5550102");

        // Rows of one contact (same name from the phone) keep the first number.
        samePersonRows(lists, service, "sam@example.com", "5550102");
        GatedPhoneService.onVcAction(GatedPhoneService.ACT_DIAL, "sam@example.com", "Sam");
        equal("5550102", dialed[0]);
        samePersonRows(lists, service, "5550199", "5550102");
        checkSamDial(dialed, dialResult, "5550102");
        samePersonRows(lists, service, "facetime-sam-5550199", "sam@example.com");
        checkSamDial(dialed, dialResult, "");
        setSamRows(lists, service, "+1\u00a0555\u00a00102", null);
        checkSamDial(dialed, dialResult, "+15550102");
        setSamRows(lists, service, "\u202a+1 555 0102\u202c", null);
        checkSamDial(dialed, dialResult, "+15550102");

        // A handle with digits is never shown or dialled as those digits.
        samePersonRows(lists, service, "sam2010@example.com", "sam2010@example.com");
        equal("sam2010@example.com", recents[0][0].getTelNumber());
        equal("sam2010@example.com", favorites[0][0].getTelNumber());
        GatedPhoneService.onVcAction(GatedPhoneService.ACT_DIAL, "sam2010@example.com", "Sam");
        equal("sam2010@example.com", dialed[0]);
        equal("", GatedPhoneService.sanitizeDialNumber("sam2010@example.com"));
        equal("+15550102", GatedPhoneService.sanitizeDialNumber("+1 (555) 010-2"));
        equal("+15550102", GatedPhoneService.sanitizeDialNumber("TEL:+1 555 0102"));
        // A pressed handle row of a look-alike contact dials that handle, not the other number.
        setSamRows(lists, service, "sam@example.com", "5550102");
        GatedPhoneService.onVcAction(GatedPhoneService.ACT_DIAL, "sam@example.com", "Sam");
        equal("sam@example.com", dialed[0]);
        samePersonRows(lists, service, "", "");
        dialed[0] = "";
        GatedPhoneService.onVcAction(GatedPhoneService.ACT_DIAL, "", "Sam 2");
        equal("", dialed[0]);

        GatedPhoneService.resetSession();
        checkSamDial(dialed, dialResult, "");
        setSamRows(lists, service, "5550101", null);
        checkSamDial(dialed, dialResult, "5550101");

        Method busCalls = GatedPhoneService.class.getDeclaredMethod("setBusCalls", CarplayBus.Data.class);
        busCalls.setAccessible(true);
        byte[] wireless = ("c.n:i:2\nc.0.num:s:301\nc.0.name:s:🚘 Éva\n"
            + "c.0.st:i:3\nc.0.dir:i:0\nc.0.id:s:wireless1\n"
            + "c.1.num:s:302\nc.1.name:s:🇷🇴☝🏽\nc.1.st:i:3\nc.1.dir:i:0\n"
            + "c.1.id:s:wireless2\n").getBytes("UTF-8");
        busCalls.invoke(service, CarplayBus.parseText(wireless, wireless.length));
        equal("Éva", calls[0][0].getPbName());
        wireName(new BAPString(100), calls[0][0].getPbName(), "Éva");
        equal("", calls[0][1].getPbName());
        equal("302", calls[0][1].getTelNumber());
        GatedPhoneService.onCarPlayCalls(new CallState[]{
            new CallState("+15550102", "+1 (555) 010-2", 3, 0, "test0")});
        equal("", calls[0][0].getPbName());
        GatedPhoneService.onCarPlayCalls(new CallState[]{
            new CallState("+15550102", "\u200e+1 (555) 010-2\u200e", 3, 0, "test0")});
        equal("", calls[0][0].getPbName());

        StringBuilder prefix = new StringBuilder();
        for (int i = 0; i < 95; i++) prefix.append('A');
        String retained = prefix + "𐐀";
        GatedPhoneService.onCarPlayCalls(new CallState[]{
            new CallState("301", retained + "𐐀👋", 3, 0, "test1"),
            new CallState("302", "❤️✌🏽☝🏽❤‍🔥👁‍🗨", 3, 0, "test2")
        });
        equal(retained, calls[0][0].getPbName());
        wireName(new BAPString(100), calls[0][0].getPbName(), retained);
        equal("", calls[0][1].getPbName());
        equal("302", calls[0][1].getTelNumber());
        equal("Ana 42 #*", CockpitContactName.clean("Ana  42 #*"));
        equal("e\u0301 ك\u200dบ", CockpitContactName.clean("e\u0301 ك\u200dบ"));
        equal("a b", CockpitContactName.clean("\ud800 a\u200d👋  b\udc00\ufe0e"));
        equal("✌ ☝ ©", CockpitContactName.clean("✌ ☝ ©🏽"));
        equal("❤", CockpitContactName.clean("❤\ufe0e‍🔥"));
        System.out.println("PASS cockpit recents, favourites, wired DSI and wireless iAP2 callers, dial ambiguity and stock BAP UTF-8 bytes");
    }
}
