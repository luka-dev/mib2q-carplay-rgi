package com.luka.carplay.connectivity;

import com.luka.carplay.connectivity.ModUpdateClient.Reply;
import com.luka.carplay.connectivity.ModUpdateMenu.Row;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.HMIService;
import de.audi.atip.hmi.event.EventDispatcher;
import de.audi.atip.hmi.event.RunnableEvent;
import de.audi.atip.interapp.media.IMediaService;
import de.audi.atip.interapp.media.IMediaServiceListener;
import de.audi.atip.interapp.media.MediaSlotInfo;
import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.lang.reflect.Proxy;
import java.lang.reflect.InvocationHandler;
import java.net.Socket;
import java.net.URL;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.TimeUnit;
import org.dsi.ifc.generalvehiclestates.DSIGeneralVehicleStates;
import org.dsi.ifc.generalvehiclestates.DSIGeneralVehicleStatesListener;
import org.dsi.ifc.powermanagement.DSIPowerManagement;
import org.dsi.ifc.powermanagement.DSIPowerManagementListener;
import org.osgi.framework.BundleContext;
import org.osgi.framework.ServiceReference;
import org.osgi.framework.ServiceRegistration;

/** Real menu session and decoder. --live needs a fresh isolated server.py --port 0 --java. */
public final class ModUpdateMenuTest {
    static final String NONCE = "0123456789abcdef0123456789abcdef";
    static final String OPERATION = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    static final String OTHER = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    static final String NEXT = "fedcba9876543210fedcba9876543210";
    static final String FILE = "1234567890abcdef";
    final LinkedBlockingQueue<RunnableEvent> queue = new LinkedBlockingQueue<>();
    final ModUpdateMenu menu;
    final String[] words = ModUpdateText.forLocale("en");
    int draws;

    static void check(boolean condition, String label) {
        if (!condition) throw new AssertionError(label);
    }

    static <T> T proxy(Class<T> type, InvocationHandler h) {
        return type.cast(Proxy.newProxyInstance(type.getClassLoader(), new Class<?>[]{type}, h));
    }

    ModUpdateMenuTest(ModUpdateClient client) {
        this(client, null);
    }

    ModUpdateMenuTest(ModUpdateClient client, BundleContext context) {
        EventDispatcher dispatcher = proxy(EventDispatcher.class, (o, m, a) -> {
            check("postEvent".equals(m.getName()), "unexpected dispatcher call");
            queue.add((RunnableEvent)a[0]);
            return null;
        });
        HMIService hmi = proxy(HMIService.class, (o, m, a) -> dispatcher);
        IFrameworkAccess fw = proxy(IFrameworkAccess.class, (o, m, a) ->
            "getBundleCxt".equals(m.getName()) ? context : hmi);
        menu = new ModUpdateMenu(fw, ignored -> draws++, words, client);
    }

    void dispatch() throws Exception {
        RunnableEvent event = queue.poll(8, TimeUnit.SECONDS);
        check(event != null, "worker did not post a reply");
        event.getRunnable().run();
    }

    Row action(String action) {
        for (Row row : menu.rows()) if (action.equals(row.action)) return row;
        return null;
    }

    Row need(String action) {
        Row found = action(action);
        check(found != null, "missing action " + action.split(" ")[0]);
        return found;
    }

    boolean has(String text) {
        for (Row row : menu.rows()) if (row.text.equals(text)) return true;
        return false;
    }

    void click(String action) throws Exception {
        Row row = need(action);
        menu.choose(row);
        menu.choose(row); // a queued duplicate must not trigger a second request
        if (!action.startsWith("?")) dispatch();
    }

    static Reply decode(String body) throws IOException {
        return ModUpdateClient.read(new ByteArrayInputStream(body.getBytes("US-ASCII")));
    }

    static void malformed(String body) throws Exception {
        try {
            decode(body);
            throw new AssertionError("accepted malformed reply");
        } catch (IOException expected) {}
    }

    static void protocol() throws Exception {
        String good = "nonce=" + NONCE + "\nphase=browse\noperation=" + OPERATION + "\n";
        malformed("nonce=" + NONCE + "\nphase=installing\nabortable=1\n\n");
        malformed("nonce=" + NONCE + "\nphase=installing\noperation=invalid\n\n");
        malformed("nonce=" + NONCE + "\nphase=installing\noperation=" + OPERATION + "\nabortable=yes\n\n");
        malformed(good);
        malformed(good + "nonce=" + NONCE + "\n\n");
        malformed(good + "item=1234 bad\n\n");
        malformed(good + "item=" + FILE + " bad\rdata\n\n");
        malformed(good + "code=9\n\n");
        malformed(good + "progress=101\n\n");
        malformed(good + "url=http://unsafe:1234/#secret\n\n");
        malformed(good + "message=" + new String(new char[513]).replace('\0', 'a') + "\n\n");
        malformed("phase=idle\nnonce=bad nonce\n\n");
        malformed("phase=new\nnonce=" + NONCE + "\n\n");
        check(decode(good + "item=" + FILE + " install_a.zip (64 B)\n\n").items.size() == 1, "file list");
        for (String lang : "en ar cs da de el es fi fr hu it ja ms nb nl pl pt ro ru sl sv tr uk zh zh_HK".split(" ")) {
            String[] words = ModUpdateText.forLocale(lang);
            check(words.length == ModUpdateText.WIFI2 + 1, "translation size");
            for (String word : words) check(!word.trim().isEmpty(), "translation empty");
            if (!lang.equals("en")) check(!"Software update".equals(words[0]), "fallback " + lang);
        }
        check(ModUpdateText.forLocale("ua_UA")[0].equals(ModUpdateText.forLocale("uk")[0]), "ua alias");
        check(!ModUpdateText.forLocale("zh_HK")[0].equals(ModUpdateText.forLocale("zh")[0]), "zh_HK");
        check(ModUpdateText.forLocale("xx")[0].equals(ModUpdateText.forLocale("en")[0]), "English fallback");
    }

    static class Script extends ModUpdateClient {
        final LinkedBlockingQueue<String> commands = new LinkedBlockingQueue<>();
        final LinkedBlockingQueue<String> replies = new LinkedBlockingQueue<>();
        volatile String nonce = NONCE, operation = OPERATION;
        volatile Thread worker;

        Reply exchange(String command) throws IOException {
            worker = Thread.currentThread();
            commands.add(command);
            try {
                String reply = replies.take();
                if (reply.equals("IO")) throw new IOException();
                return decode("nonce=" + nonce + "\noperation=" + operation
                    + "\nreadonly=0\nversion=a\ntarget=b\n" + reply + "\n\n");
            } catch (InterruptedException stopped) { throw new IOException(); }
        }

        void expect(String cmd) throws Exception {
            check((cmd + (cmd.equals("STATE") ? "" : " " + nonce)).equals(commands.poll(3, TimeUnit.SECONDS)),
                  "wrong command or token for " + cmd);
        }

        void back(ModUpdateMenuTest test, boolean cancel) throws Exception {
            replies.add("phase=idle");
            test.menu.close();
            worker.join(3000);
            check(!worker.isAlive(), "worker outlived BACK");
            if (cancel) expect("CANCEL");
            check(commands.isEmpty(), "BACK sent an extra command or cancelled another operation");
        }
    }

    static void ownership(boolean replace) throws Exception {
        Script client = new Script();
        ModUpdateMenuTest test = new ModUpdateMenuTest(client);
        client.replies.add("phase=idle");
        test.menu.start();
        test.dispatch();
        client.expect("STATE");
        client.replies.add("phase=pairing\naccepted=1");
        test.click("OPEN internal");
        client.expect("OPEN internal");
        // The next STATE can report either our phone or a new operation after
        // another controller cancelled ours. Phase and new nonce look identical.
        client.nonce = NEXT;
        if (replace) client.operation = OTHER;
        client.replies.add("phase=approve");
        test.click("STATE");
        client.expect("STATE");
        client.back(test, !replace);
    }

    static void switching(boolean rollback, boolean back, boolean committed) throws Exception {
        Script client = new Script();
        ModUpdateMenuTest test = new ModUpdateMenuTest(client);
        client.replies.add("phase=idle");
        test.menu.start();
        test.dispatch();
        client.expect("STATE");
        String approved = "\naccepted=1\nsimulation=1\nsafe=1";
        if (rollback) {
            client.replies.add("phase=history\nrollback=1" + approved);
            test.click("HISTORY");
            client.expect("HISTORY");
        } else {
            client.replies.add("phase=browse\nitem=" + FILE + " install_a.zip (64 B)" + approved);
            test.click("SD 1");
            client.expect("SD 1");
            client.replies.add("phase=selected" + approved);
            test.click("SELECT " + FILE);
            client.expect("SELECT " + FILE);
            client.replies.add("phase=verified" + approved);
            test.click("CHECK");
            client.expect("CHECK");
        }
        String action = rollback ? "ROLLBACK" : "INSTALL";
        test.click("?" + action);
        client.replies.add("phase=installing\nabortable=1\nprogress=10" + approved);
        test.click(action);
        client.expect(action);
        Row cancel = test.need("CANCEL");
        if (committed) {
            client.replies.add("phase=installing\nabortable=0\nprogress=80");
            test.dispatch(); // only STATE may be polled, never INSTALL/ROLLBACK
            client.expect("STATE");
            check(test.action("CANCEL") == null, "cancel after commitment");
            test.menu.choose(cancel);
            check(client.commands.isEmpty(), "stale cancellation survived commitment");
        }
        if (back) client.back(test, !committed);
        else {
            client.replies.add("phase=idle\naccepted=1");
            test.click("CANCEL");
            client.expect("CANCEL");
            client.back(test, false);
        }
    }

    static void scripted() throws Exception {
        Script client = new Script();
        ModUpdateMenuTest test = new ModUpdateMenuTest(client);
        check(client.commands.isEmpty(), "connection on construction");
        test.menu.start();
        client.expect("STATE");
        client.replies.add("phase=verified\nsimulation=1\nsafe=1");
        test.dispatch();
        check(test.action("?INSTALL") == null, "re-entry resumed unchecked install");
        for (String permissions : new String[]{"safe=1", "simulation=1", "simulation=1\nsafe=0",
                "simulation=1\nsafe=1\naccepted=0"}) {
            client.replies.add("phase=selected");
            test.click("STATE");
            client.expect("STATE");
            client.replies.add("phase=verified\n" + permissions);
            test.click("CHECK");
            client.expect("CHECK");
            check(test.action("?INSTALL") == null, "insufficient approval");
        }
        client.replies.add("phase=history\nhistory=first\nhistory=second\nrollback=1\nsimulation=1\nsafe=1\naccepted=1");
        test.click("STATE");
        client.expect("STATE");
        check(test.has("first") && test.has("second"), "multi-row history");
        test.click("?ROLLBACK");
        check(test.action("ROLLBACK") != null && client.commands.isEmpty(), "rollback before consent");
        client.replies.add("IO");
        test.click("ROLLBACK");
        client.expect("ROLLBACK");
        check(test.has(test.words[ModUpdateText.UNAVAILABLE]) && test.action("ROLLBACK") == null, "timeout retried");
        client.replies.add("phase=idle");
        test.click("STATE");
        client.expect("STATE");
        test.menu.choose(test.need("OPEN internal"));
        client.expect("OPEN internal");
        int draws = test.draws;
        test.menu.close();
        client.replies.add("phase=pairing\naccepted=1");
        client.expect("CANCEL");
        client.replies.add("phase=idle");
        test.dispatch();
        check(test.draws == draws, "late reply redrew a closed screen");
    }

    static void vehicle() {
        List<Object> listeners = new ArrayList<>();
        List<Object> cleared = new ArrayList<>();
        int[] released = {0}, stops = {0};
        InvocationHandler dsi = (o, m, a) -> {
            if (m.getName().equals("setNotification")) listeners.add(a[1]);
            else if (m.getName().equals("clearNotification")) cleared.add(a[1]);
            else throw new AssertionError("unexpected DSI command " + m.getName());
            return null;
        };
        ServiceReference gear = proxy(ServiceReference.class, (o, m, a) -> null);
        ServiceReference power = proxy(ServiceReference.class, (o, m, a) -> null);
        BundleContext context = proxy(BundleContext.class, (o, m, a) -> {
            if (m.getName().equals("getServiceReference"))
                return DSIGeneralVehicleStates.class.getName().equals(a[0]) ? gear : power;
            if (m.getName().equals("getService"))
                return a[0] == gear ? proxy(DSIGeneralVehicleStates.class, dsi) : proxy(DSIPowerManagement.class, dsi);
            if (m.getName().equals("ungetService")) { released[0]++; return true; }
            throw new AssertionError("unexpected OSGi call");
        });
        IFrameworkAccess fw = proxy(IFrameworkAccess.class, (o, m, a) -> context);
        ModUpdateVehicle vehicle = new ModUpdateVehicle(fw, () -> stops[0]++);
        vehicle.open();
        DSIGeneralVehicleStatesListener g = (DSIGeneralVehicleStatesListener)listeners.get(0);
        DSIPowerManagementListener p = (DSIPowerManagementListener)listeners.get(1);
        g.updateVehicleStandstill(true, 1);
        p.updatePowerManagementState(1, 0, 1);
        check(stops[0] == 0, "spurious stop");
        g.updateVehicleStandstill(false, 1);
        check(stops[0] == 1, "movement did not veto");
        vehicle.close();
        vehicle.close();
        p.updateTStandbyPopup(true, 1);
        check(stops[0] == 1 && released[0] == 2 && cleared.equals(listeners), "old generation or leaked subscriptions");
        vehicle = new ModUpdateVehicle(fw, () -> stops[0]++);
        vehicle.open();
        ((DSIPowerManagementListener)listeners.get(3)).updateTStandbyPopup(true, 1);
        check(stops[0] == 2, "standby warning did not veto");
        vehicle.close();
    }

    private static MediaSlotInfo card(int slot, String path, int type, boolean readOnly) {
        return proxy(MediaSlotInfo.class, (o, m, a) -> {
            switch (m.getName()) {
                case "getSlotIdx": return slot;
                case "getName": return "CARD";
                case "getMountPoint": return path;
                case "isReadOnly": return readOnly;
                case "isEmpty": return path == null;
                case "getType": return type;
                case "getSourceType": return IMediaService.SOURCE_SDCARD;
                default: throw new AssertionError(m.getName());
            }
        });
    }

    private static final String NATIVE = "\nnative=1\nsimulation=0\nsafe=0\naccepted=1";
    private static final int FILESYSTEM = MediaSlotInfo.MEDIATYPE_FILESYTEM;

    private static final class Media {
        final Script client = new Script();
        final ModUpdateMenuTest test;
        volatile IMediaServiceListener listener;
        volatile int subscriptions, releases;

        Media(MediaSlotInfo... slots) {
            BundleContext context = proxy(BundleContext.class, (o, m, a) -> {
                if (m.getName().equals("getServiceReference")) return null; // no vehicle DSI
                check(m.getName().equals("registerService") && a.length == 3 && a[2] == null
                      && IMediaServiceListener.class.getName().equals(a[0]), "registration contract");
                check(Thread.currentThread() == client.worker, "registration outside worker");
                subscriptions++;
                listener = (IMediaServiceListener)a[1];
                check(listener.getTerminalID() == 0, "terminal");
                change(slots); // synchronous delivery before returning the registration
                return proxy(ServiceRegistration.class, (r, method, args) -> {
                    check(method.getName().equals("unregister") && Thread.currentThread() == client.worker,
                          "unregister outside worker");
                    releases++;
                    return null;
                });
            });
            test = new ModUpdateMenuTest(client, context);
        }

        void change(MediaSlotInfo... cards) {
            listener.sourceListChanged(Collections.singletonMap(IMediaService.SOURCE_SDCARD, Arrays.asList(cards)));
        }

        void start(String reply) throws Exception {
            test.menu.start();
            client.expect("STATE");
            check(subscriptions == 0, "eager listener");
            client.replies.add(reply);
            test.dispatch();
        }

        void refresh(MediaSlotInfo... cards) throws Exception {
            change(cards);
            client.expect("STATE");
            client.replies.add("phase=idle" + NATIVE);
            test.dispatch();
        }

        void verifyCard(String flags) throws Exception {
            start("phase=idle" + flags);
            client.replies.add("phase=browse\nitem=" + FILE + " install_a.zip (64 B)" + flags);
            test.click("SD 1");
            client.expect("SD 1 A");
            client.replies.add("phase=selected" + flags);
            test.click("SELECT " + FILE);
            client.expect("SELECT " + FILE);
            client.replies.add("phase=verified" + flags);
            test.click("CHECK");
            client.expect("CHECK");
        }

        void close(boolean cancel) throws Exception {
            client.back(test, cancel);
            check(releases == subscriptions, "leaked or repeated unregistration");
            if (listener != null) change();
            check(client.commands.isEmpty() && test.queue.isEmpty(), "callback after BACK");
        }
    }

    static void nativeMedia() throws Exception {
        MediaSlotInfo right = card(1, "/fs/sda0", FILESYSTEM, false);
        MediaSlotInfo left = card(0, "/fs/sdb0", FILESYSTEM, true);
        Media media = new Media(right);
        ModUpdateMenuTest test = media.test;
        Script client = media.client;
        media.start("phase=idle" + NATIVE);
        check(media.subscriptions == 1, "no native media listener");
        check(test.action("SD 1") == null && test.action("?OPEN sd1") == null, "absent SD1");
        test.need("SD 2");
        test.click("?OPEN sd2");
        Row oldConfirm = test.need("OPEN sd2");
        media.change(right, left);
        test.menu.choose(oldConfirm); // change received, HMI event still queued
        client.expect("STATE");
        client.replies.add("phase=idle" + NATIVE);
        test.dispatch();
        test.menu.choose(oldConfirm);
        check(test.action("OPEN sd2") == null && test.action("?OPEN sd1") == null, "stale consent or write protection");
        client.replies.add("phase=browse\nitem=" + FILE + " install_a.zip (64 B)" + NATIVE);
        test.click("SD 1");
        client.expect("SD 1 B");
        Row oldSelection = test.need("SELECT " + FILE);
        media.change(right, left); // identical mount and name are insufficient evidence
        test.menu.choose(oldSelection);
        client.expect("CANCEL");
        client.replies.add("phase=idle" + NATIVE);
        test.dispatch();
        test.menu.choose(oldSelection);
        check(client.commands.isEmpty() && test.action(oldSelection.action) == null, "old SD selection survived");
        for (MediaSlotInfo invalid : new MediaSlotInfo[]{
                card(0, null, FILESYSTEM, false), card(0, "/fs/sdc0", FILESYSTEM, false),
                card(0, "/fs/sda0/..", FILESYSTEM, false), card(2, "/fs/sda0", FILESYSTEM, false),
                card(0, "/fs/sda0", MediaSlotInfo.MEDIATYPE_SYSTEM_UPDATE, false),
                card(0, "/fs/sda0", MediaSlotInfo.MEDIATYPE_NAVIGATION_DATABASE, false)}) {
            media.refresh(invalid);
            check(test.action("SD 1") == null && test.action("?OPEN sd1") == null, "unsupported SD");
        }
        media.refresh(right, card(0, "/fs/sda0", FILESYSTEM, false));
        check(test.action("SD 1") == null && test.action("SD 2") == null, "ambiguous mount");
        media.refresh(right, right);
        check(test.action("SD 2") == null, "duplicate slot");
        media.refresh(right);
        test.click("?OPEN sd2");
        test.menu.choose(test.need("OPEN sd2"));
        client.expect("OPEN sd2 A");
        media.listener.sourceAvailable(IMediaService.SOURCE_SDCARD, false);
        client.nonce = NEXT;
        client.replies.add("phase=pairing\ncode=123456" + NATIVE);
        client.expect("CANCEL");
        client.replies.add("phase=idle" + NATIVE);
        test.dispatch(); // stale OPEN reply
        check(!test.has("Code  123456"), "old pairing reached HMI");
        test.dispatch();
        check(test.action("SD 2") == null, "removed SD");
        client.replies.add("phase=pairing\nurl=http://127.0.0.1:8080/#dummy\ncode=123456" + NATIVE);
        test.click("OPEN internal");
        client.expect("OPEN internal");
        check(test.has("http://127.0.0.1:8080/") && test.has("Code  123456"), "native address and code");
        media.change(right);
        client.expect("STATE"); // do not cancel unrelated internal storage
        client.replies.add("phase=approve\ncode=123456" + NATIVE);
        test.dispatch();
        test.need("PAIR");
        check(media.subscriptions == 1, "listener recreated");
        media.close(true);
    }

    static void nativeGates() throws Exception {
        malformed("nonce=" + NONCE + "\nphase=idle\nnative=yes\n\n");
        malformed("nonce=" + NONCE + "\nphase=idle\nnative=\n\n");
        MediaSlotInfo slot = card(0, "/fs/sda0", FILESYSTEM, false);
        for (String host : new String[]{"", "\nnative=0"}) {
            Media media = new Media();
            media.start("phase=idle\nsimulation=1\nsafe=1" + host);
            media.client.replies.add("phase=browse\naccepted=1" + host);
            media.test.click("SD 2");
            media.client.expect("SD 2");
            media.close(true);
            check(media.subscriptions == 0, "host registered native listener");
        }
        Media media = new Media(slot);
        media.verifyCard(NATIVE);
        Script client = media.client;
        ModUpdateMenuTest test = media.test;
        check(test.has(test.words[ModUpdateText.BLOCKED]) && test.action("?INSTALL") == null, "native write gate");
        media.change(slot);
        client.expect("CANCEL");
        client.replies.add("phase=selected\nnative=1\naccepted=0");
        test.dispatch();
        check(test.action("CHECK") == null, "failed cancellation restored selection");
        test.need("CANCEL"); // manual retry only for this menu's operation
        client.operation = OTHER;
        client.replies.add("phase=approve\ncode=123456" + NATIVE);
        test.click("STATE");
        client.expect("STATE");
        check(test.action("PAIR") == null && test.action("CANCEL") == null, "foreign operation acquired on refresh");
        media.close(false);

        Script absent = new Script();
        test = new ModUpdateMenuTest(absent);
        absent.replies.add("phase=idle" + NATIVE);
        test.menu.start();
        test.dispatch();
        absent.expect("STATE");
        check(test.action("SD 1") == null && test.action("?OPEN sd2") == null, "missing media service");
        test.need("OPEN internal");
        absent.back(test, false);
    }

    static void nativeHistory(boolean own) throws Exception {
        Script client = new Script();
        ModUpdateMenuTest test = new ModUpdateMenuTest(client);
        String history = "phase=history\nnative=1\nrollback=1\nsimulation=1\nsafe=1";
        client.replies.add(own ? "phase=complete\nnative=1" : history);
        test.menu.start();
        test.dispatch();
        client.expect("STATE");
        if (own) {
            client.replies.add(history + "\naccepted=1");
            test.click("HISTORY");
            client.expect("HISTORY");
        }
        check((test.action("RESULT") != null) == own && (test.action("?ROLLBACK") != null) == own,
              "history escaped its menu visit");
        client.back(test, own);
    }

    static void nativeLabConsent(boolean submitted) throws Exception {
        String lab = "\nnative=1\nsimulation=1\nsafe=1\naccepted=1";
        MediaSlotInfo slot = card(0, "/fs/sda0", FILESYSTEM, false);
        Media media = new Media(slot);
        media.verifyCard(lab);
        Script client = media.client;
        ModUpdateMenuTest test = media.test;
        check(test.has(test.words[ModUpdateText.LAB]) && test.action("INSTALL") == null, "missing lab warning or consent");
        test.click("?INSTALL");
        check(!test.has(test.words[ModUpdateText.RESTART]) && !test.has(test.words[ModUpdateText.INSTALL]),
              "private copy promised CarPlay or MMI restart");
        Row oldConsent = test.need("INSTALL");
        check(client.commands.isEmpty(), "installed without explicit confirmation");
        if (submitted) {
            client.replies.add("phase=installing\nabortable=1" + lab);
            test.click("INSTALL");
            client.expect("INSTALL");
        }
        media.change(slot);
        client.expect("CANCEL");
        test.menu.choose(oldConsent); // still awaiting cancellation
        client.replies.add("phase=idle" + lab);
        test.dispatch();
        test.menu.choose(oldConsent);
        check(test.action("INSTALL") == null && client.commands.isEmpty(), "consent reused across SD generations");
        media.close(false);
    }

    void pairViaPhone() throws Exception {
        String url = null, code = null;
        for (Row row : menu.rows()) {
            if (row.text.startsWith("http://127.0.0.1:")) url = row.text;
            if (row.text.startsWith("Code  ")) code = row.text.substring(6);
            check(row.text.indexOf('#') == -1, "leaked URL secret");
        }
        check(url != null && code != null && code.length() == 6, "address or code");
        String data = "{\"code\":\"" + code + "\"}";
        try (Socket socket = new Socket("127.0.0.1", new URL(url).getPort())) {
            socket.setSoTimeout(3000);
            String head = "POST /api/pair HTTP/1.1\r\nHost: 127.0.0.1:" + socket.getPort()
                + "\r\nOrigin: " + url.substring(0,url.length()-1)
                + "\r\nContent-Type: application/json\r\nContent-Length: " + data.length() + "\r\n\r\n";
            socket.getOutputStream().write((head + data).getBytes("US-ASCII"));
            check(new java.io.BufferedReader(new java.io.InputStreamReader(socket.getInputStream(), "US-ASCII"))
                  .readLine().contains("200"), "phone pairing response");
        }
        for (int i = 0; action("PAIR") == null && i < 3; i++) dispatch();
        click("PAIR");
    }

    static void live(boolean nativeLab) throws Exception {
        BundleContext context = nativeLab ? proxy(BundleContext.class, (o, m, a) -> {
            if (m.getName().equals("getServiceReference")) return null;
            check(m.getName().equals("registerService"), "registration");
            IMediaServiceListener listener = (IMediaServiceListener)a[1];
            listener.sourceListChanged(Collections.singletonMap(IMediaService.SOURCE_SDCARD, Arrays.asList(
                card(0, "/fs/sdb0", FILESYSTEM, false), card(1, "/fs/sda0", FILESYSTEM, false))));
            return proxy(ServiceRegistration.class, (r, method, args) -> null);
        }) : null;
        ModUpdateMenuTest test = new ModUpdateMenuTest(new ModUpdateClient(), context);
        try {
            test.menu.start();
            test.dispatch();
            check(test.has(test.words[ModUpdateText.LAB]), "not a lab");
            for (String storage : new String[]{"internal","sd1","sd2"}) {
                if (!storage.equals("internal")) test.click("?OPEN " + storage);
                test.click("OPEN " + storage);
                test.pairViaPhone();
                check(test.has("Transfer  0%"), "phone not ready");
                test.click("CANCEL");
            }
            test.click("HISTORY");
            test.click("RESULT");
            test.pairViaPhone();
            check(test.has(test.words[ModUpdateText.RESULT]), "read-only session missing");
            test.click("CANCEL");
            for (int i = 1; i <= 2; i++) {
                test.click("SD " + i);
                String select = null;
                for (Row row : test.menu.rows()) if (row.text.startsWith("install_sample.zip")) select = row.action;
                check(select != null, "no SD item");
                test.click(select);
                test.click("CHECK");
                test.click("?INSTALL");
                check(test.has(test.words[ModUpdateText.RESTART]) != nativeLab, "CarPlay warning");
                if (i == 1) {
                    test.click("STATE");
                    test.click("CANCEL");
                } else {
                    test.click("INSTALL");
                    check(test.action("INSTALL") == null, "duplicate installation offered");
                    if (!nativeLab) check(test.action("CANCEL") != null, "expected a cancellable lab installation");
                    String pending = nativeLab ? "Pending bench ACK" : test.words[ModUpdateText.REBOOT];
                    for (int n = 0; n < 8 && !test.has(pending); n++) test.dispatch();
                    check(test.has(pending), "no pending result");
                }
            }
        } finally { test.menu.close(); }
        System.out.println("PASS J9 menu source to lab via TCP: Wi-Fi in three stores, phone code + PAIR, RESULT, both SD slots, CHECK, explicit CANCEL and async INSTALL, restart pending");
    }

    public static void main(String[] args) throws Exception {
        if (args.length == 1 && "--live".equals(args[0])) { live(false); return; }
        if (args.length == 1 && "--native-live".equals(args[0])) { live(true); return; }
        protocol();
        scripted();
        ownership(false);
        ownership(true);
        switching(false, false, false);
        switching(true, true, false);
        switching(false, true, true);
        vehicle();
        nativeMedia();
        nativeGates();
        nativeHistory(true);
        nativeHistory(false);
        nativeLabConsent(false);
        nativeLabConsent(true);
        System.out.println("ModUpdateMenuTest: PASS native media subscription, SD routing, replacement, stale consent, host compatibility and native write gate");
        System.out.println("ModUpdateMenuTest: PASS protocol, localization, stale replies, ownership, cancellation before commitment and DSI veto");
    }
}
