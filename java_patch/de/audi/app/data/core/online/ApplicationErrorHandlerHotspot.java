package de.audi.app.data.core.online;

import com.luka.carplay.connectivity.CarPlayWlanGuard;
import de.audi.atip.timer.Timer;
import de.audi.atip.timer.TimerListener;

/**
 * Stock de.audi.app.data.core.online.ApplicationErrorHandlerHotspot (identical
 * across US MU1316, EU MU1329, CN MU1003/MU1301/MU1404) with one-line Wireless
 * CarPlay suppression in errorSuppressed(int): when Wireless CarPlay keeps the
 * MMI WLAN AP up and Car Wi-Fi Internet is OFF, an iPhone attaching for CarPlay
 * must not trigger the unsolicited "No data connection, please insert SIM card"
 * hotspot popup (showPopup(2500004)).
 */
class ApplicationErrorHandlerHotspot extends AbstractApplicationErrorHandler implements TimerListener {
    private static final String TIMER_NAME = "ErrorHandlerHotspotTimer";
    private static final long TIMER_DELAY = 30000L;
    private final AnnoyingOrange orange;
    private final Timer wlanTimer;
    private boolean isActive = false;
    private int errorWlan = 0;
    private boolean errorShown = false;
    private boolean isErrorStable = false;
    private boolean roamingDeactivatedShown = false;

    private static final boolean isError(int i) {
        switch (i) {
            case 1:
            case 2:
            case 3:
            case 4:
            case 5:
            case 6:
            case 7:
            case 8:
            case 9:
            case 10:
            case 11:
            case 12:
            case 13:
            case 14:
            case 15:
            case 18:
                return true;
            case 0:
            case 16:
            case 17:
            case 19:
            case 20:
            case 21:
            case 22:
            default:
                return false;
        }
    }

    private static final boolean isStableError(int i) {
        switch (i) {
            case 6:
            case 7:
            case 8:
            case 9:
            case 14:
            case 15:
                return true;
            case 0:
            case 1:
            case 2:
            case 3:
            case 4:
            case 5:
            case 10:
            case 11:
            case 12:
            case 13:
            case 16:
            case 17:
            case 18:
            case 19:
            case 20:
            case 21:
            case 22:
            default:
                return false;
        }
    }

    ApplicationErrorHandlerHotspot(AnnoyingOrange annoyingOrange) {
        this.orange = annoyingOrange;
        this.wlanTimer = new Timer(TIMER_NAME, TIMER_DELAY, true, this);
    }

    void updateErrorState(int j, int i) {
        this.wlanTimer.cancel();
        this.errorWlan = i;
        this.errorShown = false;
        this.isErrorStable = isStableError(i);
        if (!this.isErrorStable) {
            this.wlanTimer.start();
        }
        if (i != 0 && i != 16 && i != 18) {
            this.roamingDeactivatedShown = false;
        }
    }

    void updateApplicationState(int i, boolean bl, boolean bl1) {
        this.isActive = bl && i != 3 && i != 4;
    }

    void notifyErrorShown(int i, int j) {
        boolean bl = this.errorWlan == j && j != 14;
        this.errorShown = i != 1 && !bl ? this.errorShown : true;
        if (j == 18) {
            this.roamingDeactivatedShown = true;
        }
    }

    boolean isActionRequired() {
        return this.isActive
            && isError(this.errorWlan)
            && !this.errorShown
            && this.isErrorStable
            && this.orange.isStartupOverAndClampOn()
            && !this.isReconnectBlocking()
            && !this.errorSuppressed(this.errorWlan);
    }

    private boolean isReconnectBlocking() {
        return !isStableError(this.errorWlan) && this.orange.isReconnect();
    }

    private boolean errorSuppressed(int i) {
        if (CarPlayWlanGuard.shouldSuppressHotspotError(i)) {
            return true;
        }
        return i == 18 && this.roamingDeactivatedShown;
    }

    void roamingSettingDeactivatedByUser() {
        this.roamingDeactivatedShown = true;
    }

    public void fireTimer(Timer timer) {
        if (TIMER_NAME.equals(timer.getName())) {
            this.isErrorStable = true;
            this.orange.retriggerErrorPresentation();
        }
    }

    public void cancelTimer(Timer timer) {
    }
}
