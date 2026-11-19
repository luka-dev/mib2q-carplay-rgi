package de.audi.app.combi.bap.app.audio;

import de.audi.app.combi.bap.app.kombipictures.IPictureProvider;
import org.dsi.ifc.global.ResourceLocator;

class AppConnectorTerminalMode$CoverArtProvider implements IPictureProvider {

    private final AppConnectorTerminalMode connector;
    private long currentEntry = -1;
    private ResourceLocator currentPicture;
    private boolean showingPicture;

    AppConnectorTerminalMode$CoverArtProvider(AppConnectorTerminalMode connector) {
        this.connector = connector;
    }

    public void requestPicture(long entryID) {
        this.requestPicture(entryID, 255);
    }

    public void requestPicture(long entryID, int sourceType) {
        respondIfCurrent(entryID, sourceType);
    }

    synchronized boolean respondIfCurrent(long entryID, int sourceType) {
        if (currentEntry != entryID || !com.luka.carplay.core.CarPlayApp.isActive() ||
                !connector.isAudioApplicationInFocus()) return false;
        connector.getCombiModule().getPictureManager()
            .responseCoverArt(entryID, sourceType, currentPicture, false);
        showingPicture = currentPicture != null;
        return true;
    }

    synchronized void update(long entryID, int sourceType, ResourceLocator picture) {
        currentEntry = entryID;
        currentPicture = picture;
        if (!connector.isAudioApplicationInFocus() || (picture == null && !showingPicture)) return;
        /* A null resource tells the stock manager to send its default artwork. */
        connector.getCombiModule().getPictureManager().responseCoverArt(entryID, sourceType, picture, true);
        showingPicture = picture != null;
    }

    synchronized void reset() {
        currentEntry = -1;
        currentPicture = null;
        showingPicture = false;
    }
}
