/*
 * Replacement for stock de.audi.app.obex.authentication.Authentication.
 *
 * Stock btstack (AddressbookServices / PbapBackend) interprets an iOS OBEX
 * 0x41 Unauthorized response during PBAP phonebook sync (e.g. fresh pairing
 * before Contacts Sync is accepted, or Wireless CarPlay handover) as requiring
 * an OBEX password and triggers DSIObexAuthenticationListener.authenticationRequired,
 * which pops up cMPOPUPBLUETOOTHOBEXMAIN ("A password must be entered for this
 * data transfer.").
 *
 * When CarPlay is active or a Wireless CarPlay phone is pairing / handing over,
 * auto-reject cleanly via DSIObexAuthentication.setAuthenticationInfo(service, "", "")
 * (the exact same abort sent by pressing Cancel) without showing popup 2500005,
 * and swallow the resulting indAuthentication(false) so ConnectivitySMM model
 * 2500207 is never disturbed. Unrelated BT phones outside CarPlay keep 100%
 * stock behavior.
 *
 * Stock class is bytecode-identical across US_MU1316, EU_MU1329, CN_MU1003,
 * CN_MU1301, and CN_MU1404. Java 1.4 / Foundation 1.1 compatible.
 */
package de.audi.app.obex.authentication;

import com.luka.carplay.connectivity.CarPlayBtProfileGuard;
import com.luka.carplay.framework.Log;
import de.audi.app.obex.core.IObexApplication;
import de.audi.app.obex.core.authentication.AbstractAuthentication;
import org.dsi.ifc.bluetooth.DSIObexAuthentication;
import org.osgi.framework.ServiceReference;

public class Authentication extends AbstractAuthentication {
    private static final String TAG = "ObexAuth";

    private volatile DSIObexAuthentication obexDsi;
    private volatile boolean suppressedPending;

    public Authentication(IObexApplication iobexapplication) {
        super(iobexapplication);
    }

    public Object addingService(ServiceReference servicereference) {
        Object svc = super.addingService(servicereference);
        if (svc instanceof DSIObexAuthentication) {
            this.obexDsi = (DSIObexAuthentication) svc;
        }
        return svc;
    }

    public void removedService(ServiceReference servicereference, Object obj) {
        if (obj instanceof DSIObexAuthentication) {
            this.obexDsi = null;
            this.suppressedPending = false;
        }
        super.removedService(servicereference, obj);
    }

    public void deinit() {
        this.obexDsi = null;
        this.suppressedPending = false;
        super.deinit();
    }

    public void authenticationRequired(int service, boolean userIdRequired, String deviceName) {
        DSIObexAuthentication dsi = this.obexDsi;
        if (dsi != null && CarPlayBtProfileGuard.shouldSuppressObexAuth(deviceName)) {
            this.suppressedPending = true;
            Log.i(TAG, "auto-rejecting Bluetooth OBEX auth popup for '"
                + (deviceName == null ? "" : deviceName)
                + "' (service=" + service + ", userIdReq=" + userIdRequired + ")");
            try {
                dsi.setAuthenticationInfo(service, "", "");
                return;
            } catch (Throwable t) {
                this.suppressedPending = false;
                Log.w(TAG, "setAuthenticationInfo auto-reject failed, falling back to stock popup: " + t);
            }
        }
        this.suppressedPending = false;
        super.authenticationRequired(service, userIdRequired, deviceName);
    }

    public void indAuthentication(boolean success) {
        if (this.suppressedPending) {
            this.suppressedPending = false;
            Log.i(TAG, "ignoring indAuthentication(" + success + ") for auto-rejected OBEX auth");
            return;
        }
        super.indAuthentication(success);
    }

    protected void showPopup() {
        this.log.log(1000000, "Authentication#showPopup(): Showing OBEX authentication popup");
        this.application.getFramework().getHMIService().showPopup(2500005);
    }
}
