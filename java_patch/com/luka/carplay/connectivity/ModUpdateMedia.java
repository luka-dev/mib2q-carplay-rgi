/* One stock SD subscription, scoped to a native update menu visit. */
package com.luka.carplay.connectivity;

import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.interapp.media.IMediaService;
import de.audi.atip.interapp.media.IMediaServiceListener;
import de.audi.atip.interapp.media.MediaSlotInfo;
import java.util.List;
import java.util.Map;
import org.osgi.framework.BundleContext;
import org.osgi.framework.ServiceRegistration;

final class ModUpdateMedia implements IMediaServiceListener {
    // MediaSlotInfo exposes no unique media ID. Even a list with the same names
    // and mount points must invalidate an old selection and its confirmation.
    static final class Slots {
        private final String[] mounts = new String[2];
        private final boolean[] readOnly = new boolean[2];

        String mount(int index, boolean write) {
            return write && readOnly[index] ? null : mounts[index];
        }

        static Slots copy(Map sources) {
            Slots result = new Slots();
            if (sources == null) return result;
            Object sd = sources.get(new Integer(IMediaService.SOURCE_SDCARD));
            if (!(sd instanceof List)) return result;
            List slots = (List)sd;
            if (slots.size() > 2) return result;
            int seen = 0;
            String previous = null;
            for (int i = 0; i < slots.size(); i++) {
                MediaSlotInfo slot = (MediaSlotInfo)slots.get(i);
                int index = slot.getSlotIdx();
                if (index < 0 || index > 1 || (seen & (1 << index)) != 0) return new Slots();
                seen |= 1 << index;
                if (slot.isEmpty()) continue;
                String path = slot.getMountPoint();
                if (previous != null && previous.equals(path)) return new Slots();
                previous = path;
                if (slot.getSourceType() != IMediaService.SOURCE_SDCARD
                        || slot.getType() != MediaSlotInfo.MEDIATYPE_FILESYTEM) continue;
                // Never send a stock-provided path to the service. Device letters
                // reflect mount order, independently of physical slot numbers.
                if ("/fs/sda0".equals(path)) result.mounts[index] = "A";
                else if ("/fs/sdb0".equals(path)) result.mounts[index] = "B";
                result.readOnly[index] = slot.isReadOnly();
            }
            return result;
        }
    }

    private final ModUpdateMenu menu;
    private ServiceRegistration registration;
    Slots slots = new Slots(); // guarded by menu

    private ModUpdateMedia(ModUpdateMenu menu) { this.menu = menu; }

    static ModUpdateMedia open(ModUpdateMenu menu, IFrameworkAccess fw) {
        ModUpdateMedia media = new ModUpdateMedia(menu);
        try {
            BundleContext context = fw.getBundleCxt();
            if (context == null) return null;
            media.registration = context.registerService(IMediaServiceListener.class.getName(), media, null);
            return media.registration == null ? null : media;
        } catch (Throwable unavailable) { return null; }
    }

    void close() {
        try { registration.unregister(); } catch (Throwable ignored) { }
    }

    // The tracker can deliver this synchronously under its lock during
    // registerService. Only publish a snapshot and wake the worker here.
    public void sourceListChanged(Map sources) {
        Slots next;
        try { next = Slots.copy(sources); }
        catch (RuntimeException malformed) { next = new Slots(); }
        synchronized (menu) {
            slots = next;
            menu.mediaChanged(this);
        }
    }

    public int getTerminalID() { return 0; }
    public void sourceAvailable(int source, boolean available) {
        if (source == IMediaService.SOURCE_SDCARD && !available) sourceListChanged(null);
    }
    public void updateActiveSource(MediaSlotInfo slot, boolean active) { }
    public void updatePlaybackState(int state) { }
    public void sourceDeactivated() { }
}
