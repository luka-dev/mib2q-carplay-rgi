/* One bounded loopback request per action. No HTTP, filesystem paths or shell in the HMI. */
package com.luka.carplay.connectivity;

import java.io.BufferedInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.util.ArrayList;
import java.util.Hashtable;
import java.util.List;

class ModUpdateClient {
    private static final String PHASES = " idle browse pairing approve ready receiving selected verified installing reboot complete failed history recovery ";
    private static final int PORT = 19872;

    static final class Reply {
        private final Hashtable values = new Hashtable();
        final List items = new ArrayList();
        final List history = new ArrayList();
        boolean accepted;

        String get(String key) {
            String value = (String) values.get(key);
            return value == null ? "" : value;
        }

        boolean is(String phase) { return phase.equals(get("phase")); }
        boolean flag(String key) { return "1".equals(get(key)); }
        boolean pairing() { return is("pairing") || is("approve"); }
        boolean polling() { return cancellable() || is("installing"); }
        boolean sameAs(Reply other) {
            return other != null && values.equals(other.values) && items.equals(other.items) && history.equals(other.history);
        }
        boolean cancellable() {
            return (flag("native") && is("history")) || pairing() || is("receiving") || is("ready") || is("selected") || is("verified") || is("browse")
                || (is("installing") && flag("abortable"));
        }
    }

    Reply exchange(String command) throws IOException {
        Socket socket = new Socket();
        try {
            socket.connect(new InetSocketAddress("127.0.0.1", PORT), 1500);
            socket.setSoTimeout(5000);
            socket.getOutputStream().write((command + "\n").getBytes("US-ASCII"));
            return read(new BufferedInputStream(socket.getInputStream()));
        } finally {
            try { socket.close(); } catch (IOException ignored) { }
        }
    }

    private static boolean digits(String value, int base) {
        if (value.length() == 0) return false;
        for (int i = 0; i < value.length(); i++) {
            if (Character.digit(value.charAt(i), base) < 0) return false;
        }
        return true;
    }

    private static boolean validUrl(String value) {
        if (!value.startsWith("http://") || value.length() > 120) return false;
        int port = value.indexOf(':', 7);
        int hash = value.indexOf("/#", 7);
        if (port < 8 || hash <= port + 1 || hash > port + 6 || hash + 2 >= value.length()) return false;
        String p = value.substring(port + 1, hash);
        if (!digits(p, 10) || Integer.parseInt(p) < 1 || Integer.parseInt(p) > 65535) return false;
        int start = 7;
        for (int i = 0; i < 4; i++) {
            int end = i == 3 ? port : value.indexOf('.', start);
            if (end < start || end > port || end - start > 3) return false;
            String part = value.substring(start, end);
            if (!digits(part, 10) || Integer.parseInt(part) > 255) return false;
            start = end + 1;
        }
        for (int i = hash + 2; i < value.length(); i++) {
            char c = value.charAt(i);
            if (!Character.isLetterOrDigit(c) && c != '-' && c != '_') return false;
        }
        return true;
    }

    static Reply read(InputStream input) throws IOException {
        Reply r = new Reply();
        StringBuffer line = new StringBuffer();
        for (int total = 0; total < 32768; total++) {
            int c = input.read();
            if (c != '\n') {
                if (c < 32 || c > 126 || line.length() >= 512) throw new IOException();
                line.append((char)c);
                continue;
            }
            if (line.length() == 0) {
                // Command acknowledgement is not part of the comparable state.
                r.accepted = "1".equals(r.values.remove("accepted"));
                String phase = r.get("phase");
                String nonce = r.get("nonce");
                if (phase.length() == 0 || phase.indexOf(' ') >= 0 || PHASES.indexOf(" " + phase + " ") < 0
                        || nonce.length() != 32 || !digits(nonce, 16)) throw new IOException();
                String operation = r.get("operation");
                if ((r.polling() || r.is("history") || operation.length() != 0)
                        && (operation.length() != 32 || !digits(operation, 16))) throw new IOException();
                String abortable = r.get("abortable");
                if (abortable.length() != 0 && !"0".equals(abortable) && !"1".equals(abortable)) throw new IOException();
                // Older host labs omit this field. Do not silently downgrade a
                // malformed on-unit mode to the virtual-card protocol.
                if (r.values.containsKey("native") && !r.flag("native") && !"0".equals(r.get("native")))
                    throw new IOException();
                String code = r.get("code");
                String progress = r.get("progress");
                if (code.length() != 0 && (code.length() != 6 || !digits(code, 10))) throw new IOException();
                if (r.get("url").length() != 0 && !validUrl(r.get("url"))) throw new IOException();
                if (progress.length() != 0 && (progress.length() > 3 || !digits(progress, 10)
                        || Integer.parseInt(progress) > 100)) throw new IOException();
                return r;
            }
            String text = line.toString();
            line.setLength(0);
            int separator = text.indexOf('=');
            if (separator <= 0) throw new IOException();
            String key = text.substring(0, separator);
            String value = text.substring(separator + 1);
            if ("item".equals(key)) {
                if (r.items.size() >= 24 || value.length() < 18 || value.length() > 177
                        || value.charAt(16) != ' ' || !digits(value.substring(0, 16), 16)) throw new IOException();
                r.items.add(value);
            } else if ("history".equals(key)) {
                if (r.history.size() >= 16) throw new IOException();
                r.history.add(value);
            } else if (r.values.size() >= 32 || r.values.put(key, value) != null) {
                throw new IOException();
            }
        }
        throw new IOException();
    }
}
