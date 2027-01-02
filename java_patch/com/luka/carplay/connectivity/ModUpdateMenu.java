/* A single visit to Software Update. Only the worker touches sockets and OSGi.
 * The HMI event queue owns the rows. A stale widget, reply or confirmation never
 * acquires the token belonging to the next screen. */
package com.luka.carplay.connectivity;

import com.luka.carplay.connectivity.ModUpdateClient.Reply;
import com.luka.carplay.connectivity.ModUpdateMedia.Slots;
import com.luka.carplay.core.CarPlayApp;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.event.RunnableEvent;
import java.util.ArrayList;
import java.util.List;

final class ModUpdateMenu implements Runnable {
    interface View {
        void redraw(ModUpdateMenu menu);
    }

    static final class Row {
        final String text;
        final String action;
        Row(String text, String action) { this.text = text; this.action = action; }
    }

    private final View view;
    private final ModUpdateClient client;
    private final IFrameworkAccess fw;
    private final String[] words;
    private final List rows = new ArrayList();
    private Reply current;
    private boolean busy = true;
    private String confirm;
    private String checkedNonce;
    private Slots displayed;

    // One queued user action at most. A pending STATE poll can be superseded.
    private String queued = "STATE";
    private int revision;
    private boolean closed, poll;
    private ModUpdateMedia media;
    private boolean mediaDirty;

    ModUpdateMenu(IFrameworkAccess fw, View view, String[] words, ModUpdateClient client) {
        this.fw = fw;
        this.view = view;
        this.words = words;
        this.client = client;
        add(ModUpdateText.WAIT, null);
    }

    void start() {
        Thread worker = new Thread(this, "carplay-mod-update");
        worker.setDaemon(true);
        worker.start();
    }

    synchronized void close() {
        closed = true;
        queued = null;
        notifyAll();
    }

    // Called with this monitor held. During registerService, the listener
    // records its first snapshot before we attach it to the menu.
    void mediaChanged(ModUpdateMedia source) {
        if (closed || media != source) return;
        mediaDirty = true;
        notifyAll();
    }

    private Slots slots() { return media == null ? null : media.slots; }

    private void closeMedia() {
        ModUpdateMedia old;
        synchronized (this) {
            old = media;
            media = null;
            mediaDirty = false;
        }
        if (old != null) old.close();
    }

    private Slots syncMedia(Reply result, Slots observed) {
        if (result == null) return observed;
        if (!result.flag("native")) {
            closeMedia();
            return null;
        }
        synchronized (this) {
            if (closed || media != null) return observed;
        }
        ModUpdateMedia opened = ModUpdateMedia.open(this, fw);
        synchronized (this) {
            media = opened;
            return slots();
        }
    }

    private static boolean usesCard(String command) {
        return command.startsWith("SD ") || command.startsWith("OPEN sd");
    }

    private void post(Runnable task) {
        fw.getHMIService().getEventDispatcher().postEvent(new RunnableEvent(task));
    }

    private void stopForVehicle() {
        close();
        post(new Runnable() {
            public void run() {
                rows.clear();
                current = null;
                add(ModUpdateText.STOPPED, null);
                add(ModUpdateText.BACK, "BACK");
                view.redraw(ModUpdateMenu.this);
            }
        });
    }

    public void run() {
        ModUpdateVehicle vehicle = null;
        Reply last = null;
        String ownedOperation = null;
        Slots bound = null;
        try {
            try {
                vehicle = new ModUpdateVehicle(fw, new Runnable() {
                    public void run() { stopForVehicle(); }
                });
                vehicle.open();
            } catch (Throwable unavailable) { /* Physical writes are disabled even without DSI. */ }
            for (;;) {
                final String command;
                final int visit;
                final Slots observed;
                synchronized (this) {
                    while (!closed && queued == null && !mediaDirty) {
                        if (poll) {
                            wait(1000L);
                            if (queued == null && !closed) queued = "STATE";
                        } else wait();
                    }
                    if (closed) return;
                    observed = slots();
                    if (mediaDirty) {
                        // A replacement may race a queued action or arrive while
                        // the worker is waiting for its reply (including OPEN).
                        if (bound != null) queued = "CANCEL " + last.get("nonce");
                        else if (queued == null || usesCard(queued)) queued = "STATE";
                        mediaDirty = false;
                    }
                    command = queued;
                    queued = null;
                    poll = false;
                    visit = revision;
                }
                Reply result = null;
                try {
                    result = client.exchange(command);
                    // A phone can advance the phase (and nonce) between polls. Only an
                    // accepted start command can transfer ownership to this menu visit.
                    String operation = result.get("operation");
                    if (result.accepted && (command.startsWith("OPEN ") || command.startsWith("RESULT ")
                            || command.startsWith("SD ") || command.startsWith("HISTORY "))) {
                        ownedOperation = operation;
                        bound = usesCard(command) ? observed : null;
                    }
                    if (operation.length() == 0 || !operation.equals(ownedOperation)) ownedOperation = null;
                    if (ownedOperation == null || !result.cancellable() || !result.flag("native")) bound = null;
                    last = result;
                } catch (java.io.IOException unavailable) { /* No retry, especially for INSTALL. */ }
                final Reply reply = result;
                final Slots snapshot = syncMedia(result, observed);
                // Never resume an unowned native transfer on re-entry, or let a
                // rejected cancellation restore actions for the previous card.
                final boolean foreign = result != null && result.flag("native") && result.cancellable()
                    && ownedOperation == null;
                final boolean replaced = bound != null && bound != snapshot;
                post(new Runnable() {
                    public void run() { received(visit, command, reply, snapshot, foreign, replaced); }
                });
            }
        } catch (Throwable stopped) {
            close();
        } finally {
            closeMedia();
            if (vehicle != null) vehicle.close();
            // The local executor owns completion once switching has started.
            if (ownedOperation != null && last != null && last.cancellable()) {
                try { client.exchange("CANCEL " + last.get("nonce")); }
                catch (java.io.IOException ignored) { /* The backend also expires sessions. */ }
            }
        }
    }

    private void received(int visit, String command, Reply reply, Slots snapshot, boolean foreign, boolean replaced) {
        synchronized (this) {
            if (closed || visit != revision || snapshot != slots()) return;
            poll = reply != null && reply.polling();
            notifyAll();
        }
        if (!busy && snapshot == displayed && reply != null && reply.sameAs(current)) return;
        displayed = snapshot;
        busy = false;
        confirm = null;
        if (reply != null && (foreign || replaced)) {
            checkedNonce = null;
            current = reply;
            rows.clear();
            add(ModUpdateText.BLOCKED, null);
            if (replaced) add(ModUpdateText.CANCEL, "CANCEL");
            add(ModUpdateText.REFRESH, "STATE");
            view.redraw(this);
            return;
        }
        if (reply == null || !reply.is("verified") || current == null
                || !current.get("operation").equals(reply.get("operation"))) checkedNonce = null;
        else if (command.startsWith("CHECK ")) checkedNonce = reply.accepted ? reply.get("nonce") : null;
        current = reply;
        render();
    }

    Row[] rows() { return (Row[])rows.toArray(new Row[rows.size()]); }

    void choose(Row row) {
        if (busy || row == null || row.action == null || !rows.contains(row)) return;
        String action = row.action;
        if (action.startsWith("?")) {
            synchronized (this) {
                if (closed || displayed != slots()) return;
                confirm = action.substring(1);
            }
            render();
            return;
        }
        if ("INSTALL".equals(action) || "ROLLBACK".equals(action)) {
            if (!action.equals(confirm) || !canSwitch(action)) return;
        }
        synchronized (this) {
            if (closed || displayed != slots()) return;
            if (usesCard(action) && current.flag("native")) {
                String mount = cardMount(action);
                if (mount == null) return;
                action += " " + mount;
            }
            busy = true;
            revision++;
            queued = "STATE".equals(action) ? action : action + " " + current.get("nonce");
            notifyAll();
        }
        rows.clear();
        add(ModUpdateText.WAIT, null);
        add(ModUpdateText.BACK, "BACK");
        view.redraw(this);
    }

    private boolean canSwitch(String action) {
        // Only a lab operation with an explicit positive decision from the bench.
        // No real-world approval inferred from missing data or a quiet vehicle.
        if (current == null || !current.flag("simulation") || !current.flag("safe")
                || !"0".equals(current.get("readonly"))) return false;
        if ("ROLLBACK".equals(action)) return current.is("history") && current.flag("rollback");
        return current.is("verified") && current.get("nonce").equals(checkedNonce)
            && current.get("version").length() > 0 && current.get("target").length() > 0;
    }

    private void add(int word, String action) { rows.add(new Row(words[word], action)); }

    private String cardMount(String action) {
        if (displayed == null) return null;
        return displayed.mount(action.endsWith("1") ? 0 : 1, !action.startsWith("SD "));
    }

    private void addCard(int word, String action) {
        if (!current.flag("native") || cardMount(action) != null) add(word, action);
    }

    private void info(String text) {
        if (text.length() == 0) return;
        // Keep status rows short enough to follow without a scrolling label.
        while (text.length() > 38) {
            int end = text.lastIndexOf(' ', 38);
            if (end < 16) end = 38;
            rows.add(new Row(text.substring(0, end), null));
            text = text.substring(end).trim();
        }
        if (text.length() > 0) rows.add(new Row(text, null));
    }

    private void render() {
        rows.clear();
        Reply r = current;
        if (r == null) {
            add(ModUpdateText.UNAVAILABLE, null);
            info("JAR  " + CarPlayApp.BUILD_ID);
            add(ModUpdateText.REFRESH, "STATE");
        } else {
            if (r.flag("simulation")) add(ModUpdateText.LAB, null);
            if (confirm != null) {
                if (confirm.startsWith("OPEN ")) {
                    info(words[ModUpdateText.WORKSPACE] + " " + confirm.substring(5).toUpperCase());
                } else {
                    info(r.get("version") + " > " + (r.get("target").length() > 0
                        ? r.get("target") : words[ModUpdateText.ROLLBACK]));
                    if (r.flag("native")) info("Private atlas copy");
                    else add(ModUpdateText.RESTART, null);
                }
                add(ModUpdateText.CANCEL, "STATE");
                add(ModUpdateText.CONFIRM, confirm);
            } else {
                build(r);
            }
        }
        view.redraw(this);
    }

    private void build(Reply r) {
        if ("0".equals(r.get("cleanup"))) add(ModUpdateText.CLEANUP, null);
        info(r.get("message"));
        if (r.is("browse")) {
            info(r.get("storage").toUpperCase());
            for (int i = 0; i < r.items.size(); i++) {
                String entry = (String)r.items.get(i);
                rows.add(new Row(entry.substring(17), "SELECT " + entry.substring(0, 16)));
            }
            if (r.items.size() == 0) add(ModUpdateText.EMPTY, null);
            addCard(ModUpdateText.SD1, "SD 1");
            addCard(ModUpdateText.SD2, "SD 2");
        } else if (r.pairing()) {
            String address = r.get("url");
            // Users enter the short code. Never render the URL fragment (QR secret).
            if (address.length() > 0) info(address.substring(0, address.indexOf('#')));
            if (r.get("code").length() > 0) {
                info(words[ModUpdateText.CODE] + "  " + r.get("code"));
                if (r.flag("readonly")) add(ModUpdateText.RESULT, null);
                if (r.is("approve")) add(ModUpdateText.PAIR, "PAIR");
            }
        } else if (r.is("ready") || r.is("receiving") || r.is("installing")) {
            if (r.flag("readonly")) add(ModUpdateText.RESULT, null);
            else if (r.flag("native") && r.is("installing")) info("Updating private atlas copy");
            else info(words[r.is("installing") ? ModUpdateText.INSTALL : ModUpdateText.TRANSFER]
                      + "  " + r.get("progress") + "%");
        } else if (r.is("selected") || r.is("verified")) {
            info(r.get("source"));
            if (r.get("filesize").length() > 0) info(r.get("filesize") + " B");
            if (r.is("selected")) add(ModUpdateText.CHECK, "CHECK");
            else {
                info(r.get("version") + " > " + r.get("target"));
                if (canSwitch("INSTALL")) {
                    if (r.flag("native")) rows.add(new Row(words[ModUpdateText.CONFIRM] + " > " + r.get("target"), "?INSTALL"));
                    else add(ModUpdateText.INSTALL, "?INSTALL");
                }
                else add(ModUpdateText.BLOCKED, null);
            }
        } else {
            info((r.flag("native") ? "Atlas  " : "Mod  ") + r.get("version"));
            info("MMI  " + r.get("mmi"));
            if (r.is("reboot")) {
                if (r.flag("native")) info("Pending bench ACK");
                else add(ModUpdateText.REBOOT, null);
            }
            if (r.is("recovery")) add(ModUpdateText.BLOCKED, null);
            if (r.is("history") || r.is("reboot") || r.is("recovery") || r.is("complete") || r.is("failed")) {
                add(ModUpdateText.HISTORY, null);
                for (int i = 0; i < r.history.size(); i++) info((String)r.history.get(i));
                if (r.history.size() == 0) add(ModUpdateText.EMPTY, null);
            }
            if (!r.is("reboot")) {
                if (!r.is("recovery") && !r.is("history")) {
                    addCard(ModUpdateText.SD1, "SD 1");
                    addCard(ModUpdateText.SD2, "SD 2");
                    add(ModUpdateText.INTERNAL, "OPEN internal");
                    addCard(ModUpdateText.WIFI1, "?OPEN sd1");
                    addCard(ModUpdateText.WIFI2, "?OPEN sd2");
                }
                if (!r.is("history")) add(ModUpdateText.HISTORY, "HISTORY");
                else {
                    add(ModUpdateText.RESULT, "RESULT");
                    if (canSwitch("ROLLBACK")) add(ModUpdateText.ROLLBACK, "?ROLLBACK");
                    add(ModUpdateText.BACK, "CANCEL");
                }
            }
        }
        if (r.cancellable() && !r.is("history")) add(ModUpdateText.CANCEL, "CANCEL");
        add(ModUpdateText.REFRESH, "STATE");
    }
}
