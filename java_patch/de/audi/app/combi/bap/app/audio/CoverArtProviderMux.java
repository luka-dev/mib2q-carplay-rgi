/*
 * Preserve stock Media cover-art requests while adding CarPlay TerminalMode cover art.
 * AbstractPictureManager has one provider slot (type 0) for every audio source; the stock
 * AppConnectorMedia registers first and AppConnectorTerminalMode must therefore multiplex,
 * never overwrite, that slot.
 */
package de.audi.app.combi.bap.app.audio;

import de.audi.app.combi.bap.app.kombipictures.IPictureManager;
import de.audi.app.combi.bap.app.kombipictures.IPictureProvider;
import java.lang.reflect.Field;
import java.util.Map;

final class CoverArtProviderMux implements IPictureProvider {
    private static final int PICTURE_TYPE_COVER_ART = 0;

    private final IPictureProvider stockMedia;
    private final AppConnectorTerminalMode$CoverArtProvider carPlay;

    private CoverArtProviderMux(IPictureProvider stockMedia,
            AppConnectorTerminalMode$CoverArtProvider carPlay) {
        this.stockMedia = stockMedia;
        this.carPlay = carPlay;
    }

    static boolean install(IPictureManager manager,
            AppConnectorTerminalMode$CoverArtProvider carPlay) {
        if (manager == null || carPlay == null) return false;
        IPictureProvider stock = findProvider(manager, PICTURE_TYPE_COVER_ART);
        if (stock == null) return false;
        if (stock instanceof CoverArtProviderMux) return true;
        manager.registerPictureProvider(PICTURE_TYPE_COVER_ART,
            new CoverArtProviderMux(stock, carPlay));
        return true;
    }

    private static IPictureProvider findProvider(IPictureManager manager, int type) {
        Class c = manager.getClass();
        while (c != null) {
            try {
                Field f = c.getDeclaredField("pictureProviders");
                f.setAccessible(true);
                Object value = f.get(manager);
                if (!(value instanceof Map)) return null;
                Object provider = ((Map) value).get(new Integer(type));
                return provider instanceof IPictureProvider ? (IPictureProvider) provider : null;
            } catch (NoSuchFieldException e) {
                c = c.getSuperclass();
            } catch (Throwable t) {
                return null;
            }
        }
        return null;
    }

    private static boolean isCarPlaySourceType(int sourceType) {
        return sourceType == 21 || sourceType == 37 || sourceType == 255 || sourceType == -1;
    }

    public void requestPicture(long entryID) {
        if (!carPlay.respondIfCurrent(entryID, 255)) stockMedia.requestPicture(entryID);
    }

    public void requestPicture(long entryID, int sourceType) {
        /* Only intercept CarPlay/BT-mapped source types (21, 37, 255, -1) while
         * CarPlay is active and in audio focus; other audio sources requesting
         * entryID == 0 must always go to stockMedia. */
        if (!isCarPlaySourceType(sourceType) || !carPlay.respondIfCurrent(entryID, sourceType)) {
            stockMedia.requestPicture(entryID, sourceType);
        }
    }
}
