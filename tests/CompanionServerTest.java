import com.luka.carplay.connectivity.CompanionServer;
import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.net.Socket;

/** The menu's side of the carplay-companion protocol over a real socket. */
public final class CompanionServerTest {
    static int changes;
    static void check(boolean ok, String what) { if (!ok) throw new AssertionError(what); }

    static void waitFor(CompanionServer srv, int state, String what) throws Exception {
        for (int i = 0; i < 300 && srv.reportState() != state; i++) Thread.sleep(10);
        check(srv.reportState() == state, what + " (state " + srv.reportState() + ")");
    }

    static Socket connect(CompanionServer srv) throws Exception {
        Socket s = new Socket("127.0.0.1", srv.getBoundPort());
        s.setSoTimeout(3000);
        return s;
    }

    static void say(Socket s, String text) throws Exception {
        s.getOutputStream().write(text.getBytes("UTF-8"));
        s.getOutputStream().flush();
    }

    /** Press until the server has seen the client: accept() runs in its own thread. */
    static BufferedReader press(CompanionServer srv, Socket s) throws Exception {
        say(s, "report=no_card\n");
        waitFor(srv, CompanionServer.REPORT_NO_CARD, "client seen");
        say(s, "report=saved\n");
        waitFor(srv, CompanionServer.REPORT_SAVED, "client heard");
        srv.requestReport();
        check(srv.reportState() == CompanionServer.REPORT_BUSY, "a press shows at once");
        BufferedReader in = new BufferedReader(new InputStreamReader(s.getInputStream(), "UTF-8"));
        check("report".equals(in.readLine()), "request received");
        return in;
    }

    public static void main(String[] args) throws Exception {
        CompanionServer srv = new CompanionServer(0, new Runnable() { public void run() { changes++; } });
        srv.start();
        for (int i = 0; i < 300 && srv.getBoundPort() < 0; i++) Thread.sleep(10);
        check(srv.reportState() == CompanionServer.REPORT_IDLE, "idle at start");

        srv.requestReport();
        waitFor(srv, CompanionServer.REPORT_FAILED, "a press without the companion fails");

        Socket first = connect(srv);
        BufferedReader in = press(srv, first);
        srv.requestReport();
        srv.requestReport();
        first.setSoTimeout(200);
        try { check(in.readLine() == null, "pressed twice, asked twice"); }
        catch (java.net.SocketTimeoutException expected) { }

        say(first, "report=busy\nreport=no_");
        say(first, "card\n");
        waitFor(srv, CompanionServer.REPORT_NO_CARD, "a line in two pieces");
        int before = changes;
        say(first, "other=1\n\nreport=saved\n");
        waitFor(srv, CompanionServer.REPORT_SAVED, "unknown lines are skipped");
        check(changes == before + 1, "the menu is told once per change");

        first.setSoTimeout(3000);
        press(srv, first);
        Socket second = connect(srv);
        first.close();
        waitFor(srv, CompanionServer.REPORT_FAILED, "companion gone while busy");
        press(srv, second);
        say(second, "report=saved\n");
        waitFor(srv, CompanionServer.REPORT_SAVED, "the companion comes back");
        second.close();
        Thread.sleep(100);
        check(srv.reportState() == CompanionServer.REPORT_SAVED, "a result outlives the connection");
        System.out.println("CompanionServerTest: press, results, restart of the companion PASS");
    }
}
