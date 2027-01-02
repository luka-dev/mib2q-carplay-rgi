/* Read-only tripwires for one menu visit. None of these signals authorizes a
 * vehicle write: voltage, timing and power continuity have no validated policy. */
package com.luka.carplay.connectivity;

import com.luka.carplay.core.GeneralVehicleStatesListenerBase;
import de.audi.atip.base.IFrameworkAccess;
import org.dsi.ifc.base.DSIBase;
import org.dsi.ifc.base.DSIListener;
import org.dsi.ifc.carvehiclestates.DSICarVehicleStates;
import org.dsi.ifc.generalvehiclestates.DSIGeneralVehicleStates;
import org.dsi.ifc.powermanagement.ClampSignal;
import org.dsi.ifc.powermanagement.DSIPowerManagement;
import org.dsi.ifc.powermanagement.DSIPowerManagementListener;
import org.osgi.framework.BundleContext;
import org.osgi.framework.ServiceReference;

final class ModUpdateVehicle {
    private final IFrameworkAccess fw;
    private final Runnable stop;
    private boolean closed;
    private final Subscription general = new Subscription();
    private final Subscription power = new Subscription();

    ModUpdateVehicle(IFrameworkAccess fw, Runnable stop) {
        this.fw = fw;
        this.stop = stop;
    }

    /* Construct listeners here, never in the HMI startup path. An absent service
     * leaves inspection available, with physical installation still disabled. */
    void open() {
        BundleContext context = fw.getBundleCxt();
        if (context == null) return;
        general.open(context, DSIGeneralVehicleStates.class, new Gear(),
            new int[] {DSIGeneralVehicleStates.ATTR_REVERSEGEAR,
                       DSIGeneralVehicleStates.ATTR_VEHICLESTANDSTILL,
                       DSIGeneralVehicleStates.ATTR_AUTOMATICGEARSHIFTTRANSMODE});
        power.open(context, DSIPowerManagement.class, new Power(),
            new int[] {DSIPowerManagement.ATTR_POWERMANAGEMENTSTATE,
                       DSIPowerManagement.ATTR_CLAMPSIGNAL,
                       DSIPowerManagement.ATTR_TSTANDBYPOPUP});
    }

    void close() {
        synchronized (this) { closed = true; }
        general.close();
        power.close();
    }

    private void veto() {
        synchronized (this) {
            if (closed) return;
            closed = true;
        }
        stop.run();
    }

    private final class Gear extends GeneralVehicleStatesListenerBase {
        public void updateReverseGear(boolean on, int valid) {
            if (valid == ATTRVALIDFLAG_VALID && on) veto();
        }
        public void updateVehicleStandstill(boolean still, int valid) {
            if (valid == ATTRVALIDFLAG_VALID && !still) veto();
        }
        public void updateAutomaticGearShiftTransMode(int mode, int valid) {
            if (valid == ATTRVALIDFLAG_VALID && mode != DSICarVehicleStates.GEARTRANSMISSIONMODE_POSITION_P) veto();
        }
    }

    private final class Power implements DSIPowerManagementListener {
        public void updatePowerManagementState(int state, int info, int valid) {
            if (valid == ATTRVALIDFLAG_VALID && state != DSIPowerManagement.POWERSTATE_ON) veto();
        }
        public void updateTStandbyPopup(boolean show, int valid) {
            if (valid == ATTRVALIDFLAG_VALID && show) veto();
        }
        public void updateClampSignal(ClampSignal signal, int valid) {
            if (valid == ATTRVALIDFLAG_VALID && signal != null && !signal.isClamp15()) veto();
        }
        public void updatePowerManagementStateRight(int state, int info, int valid) { }
        public void updateTelMaxPopup(boolean show, int valid) { }
        public void updateBEMState(int state, int valid) { }
        public void updateRVCActive(boolean on, int valid) { }
        public void updateChildLockState(int state, int valid) { }
        public void updateLastOn(int time, int valid) { }
        public void updateSplashScreenAnimation(int anim, int valid) { }
        public void asyncException(int error, String message, int type) { veto(); }
    }

    private static final class Subscription {
        private BundleContext context;
        private ServiceReference ref;
        private DSIBase service;
        private DSIListener listener;
        private int[] attrs;

        void open(BundleContext bc, Class type, DSIListener receiver, int[] attributes) {
            try {
                context = bc;
                ServiceReference reference = bc.getServiceReference(type.getName());
                if (reference == null) return;
                Object found = bc.getService(reference);
                if (found == null) return;
                ref = reference;
                if (!type.isInstance(found)) { close(); return; }
                service = (DSIBase)found;
                listener = receiver;
                attrs = attributes;
                service.setNotification(attrs, listener);
            } catch (Throwable unavailable) { close(); }
        }

        void close() {
            if (service != null) {
                try { service.clearNotification(attrs, listener); } catch (Throwable ignored) { }
                service = null;
            }
            if (ref != null) {
                try { context.ungetService(ref); } catch (Throwable ignored) { }
                ref = null;
            }
        }
    }
}
