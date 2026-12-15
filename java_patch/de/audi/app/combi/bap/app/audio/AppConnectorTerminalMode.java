package de.audi.app.combi.bap.app.audio;

import de.audi.app.bap.fw.functiontypes.BAPFunctionArrayFSG;
import de.audi.app.combi.bap.app.audio.list.SourceListHandler;
import de.audi.atip.base.AppNameConst;
import de.audi.atip.interapp.combi.bap.audio.CombiBAPServiceTerminalMode;
import de.audi.atip.interapp.combi.bap.audio.data.CombiBAPAudioSource;
import de.audi.atip.interapp.combi.bap.audio.data.CombiBAPCurrentStationInfo;
import de.audi.atip.interapp.combi.bap.audio.data.PlayPosition;
import de.audi.app.combi.bap.fw.AbstractCombiModule;
import de.vw.mib.bap.generated.audiosd.serializer.PlayPosition_Status;
import org.dsi.ifc.global.ResourceLocator;

public class AppConnectorTerminalMode extends AbstractAppConnectorAudio implements CombiBAPServiceTerminalMode {
    /* CarPlay cover art (the stock class delivers no CarPlay artwork): register an IPictureProvider for cluster re-requests + push the artwork to the VC
     * on each station update. */
    private static final int SOURCE_TYPE_VC = 21;
    private final AppConnectorTerminalMode$CoverArtProvider pictureProvider;
    private volatile PlayPosition lastPlayPosition;
    private boolean loggedFocusDropPos;

    protected AppConnectorTerminalMode(CombiModuleAudio combimoduleaudio) {
        super(combimoduleaudio);
        this.pictureProvider = new AppConnectorTerminalMode$CoverArtProvider(this);
        /* AppConnectorMedia has already registered stock cover-art provider type 0.  Replacing
         * that Map entry breaks later Media re-requests, so preserve it and route CarPlay IDs
         * through a small mux instead.  Direct push below remains the fallback if a variant hides
         * the provider map from reflection. */
        if (!CoverArtProviderMux.install(combimoduleaudio.getPictureManager(), this.pictureProvider)) {
            com.luka.carplay.framework.Log.w("CoverArt", "cover-art mux unavailable; direct push only");
            this.logChannel.log(100000, "[AppConnectorTerminalMode] cover-art mux unavailable; direct push only");
        }
        combimoduleaudio.getPictureManager().setNotification(0);
    }

    /* Package-private accessor for CoverArtProvider (mirrors the synthetic access$000). */
    AbstractCombiModule getCombiModule() {
        return (AbstractCombiModule) this.moduleFsg;
    }

    protected int getAudioApplication() {
        return 3;
    }

    protected String getAudioApplicationName() {
        return AppNameConst.APP_NAME_TERMINAL_MODE;
    }

    protected boolean isAudioApplicationInFocus() {
        return ((CombiModuleAudio)this.moduleFsg).getAudioApplicationFocusHandler().isTerminalModeInFocus();
    }

    public void updateActiveSource(int i, int j, int k, boolean flag, boolean flag1, int l) {
        com.luka.carplay.framework.Log.i("CoverArt",
            "BAP ActiveSource type=" + i + " inFocus=" + this.isAudioApplicationInFocus());
        CombiBAPAudioSource combibapaudiosource = new CombiBAPAudioSource();
        combibapaudiosource.setSourceType(i);
        combibapaudiosource.setSlotNumber(j);
        combibapaudiosource.setPartitionNumber(k);
        CombiBAPAudioListStates combibapaudioliststates = new CombiBAPAudioListStates();
        combibapaudioliststates.setMediaBrowserListAvailable(flag);
        combibapaudioliststates.setPresetListAvailable(flag1);
        combibapaudioliststates.setListState(l);
        this.updateActiveSource(combibapaudiosource, combibapaudioliststates);
        if (i == 37 && this.isAudioApplicationInFocus() && com.luka.carplay.core.CarPlayApp.isActive()) {
            this.pictureProvider.repushOnFocusGain(SOURCE_TYPE_VC);
            PlayPosition pos = this.lastPlayPosition;
            if (pos != null) {
                this.updatePlayPosition(pos);
            }
        }
    }

    /* Intercept the now-playing station update to push CarPlay artwork to the VC first (native order),
     * then run the stock update.  The picture URL/ID is set on the stationInfo by our now-playing send. */
    public void updateCurrentStation(CombiBAPCurrentStationInfo stationInfo) {
        this.pushCoverArt(stationInfo);
        super.updateCurrentStation(stationInfo);
    }

    public void notifyAudioApplicationInFocusChanged(int audioApp) {
        super.notifyAudioApplicationInFocusChanged(audioApp);
        if (this.isAudioApplicationInFocus() && com.luka.carplay.core.CarPlayApp.isActive()) {
            /* AbstractAppConnectorAudio.sendSourceChangeRelatedProperties() re-sends text
             * metadata, emits PlayPosition=65535/65535 (not available), and never pushes
             * cover art. Restore our cached cover art and play position immediately so
             * VC Now Playing does not lose artwork or progress bar across focus changes. */
            boolean repushedArt = this.pictureProvider.repushOnFocusGain(SOURCE_TYPE_VC);
            PlayPosition pos = this.lastPlayPosition;
            if (pos != null) {
                this.updatePlayPosition(pos);
            }
            com.luka.carplay.framework.Log.i("CoverArt",
                "BAP focus gained (app=" + audioApp + "): repushedArt=" + repushedArt
                + " repushedPos=" + (pos != null));
        }
    }

    private void pushCoverArt(CombiBAPCurrentStationInfo stationInfo) {
        try {
            if (!com.luka.carplay.core.CarPlayApp.isActive() || stationInfo == null) {
                this.pictureProvider.reset();
                this.lastPlayPosition = null;
                this.loggedFocusDropPos = false;
                return;
            }
            String url = stationInfo.getPictureURL();
            ResourceLocator resource = url == null || url.length() == 0 ? null :
                new ResourceLocator(stationInfo.getPictureID(), url);
            this.pictureProvider.update(stationInfo.getListRef(), SOURCE_TYPE_VC, resource);
        } catch (Exception e) {
            this.logChannel.log(1000000, "[AppConnectorTerminalMode#pushCoverArt] error: " + e.getMessage());
        }
    }

    public void updateSourceListTerminalMode(int[] aint, CombiBAPAudioSource[][] acombibapaudiosource) {
        this.logChannel
            .log(1000000, "[AppConnectorTerminalMode#updateSourceListTerminalMode] called (specified sourceTypes)");
        BAPFunctionArrayFSG bapfunctionarrayfsg = this.moduleFsg.getBAPFunctionArrayFSG(32);
        ((SourceListHandler)bapfunctionarrayfsg.getArrayHandler()).updateSources(3, aint, acombibapaudiosource);
    }

    public void updatePlayPosition(PlayPosition playposition) {
        this.logChannel.log(10000000, "[AppConnectorTerminalMode#updatePlayPosition] %1", playposition);
        this.lastPlayPosition = playposition;
        if (this.isAudioApplicationInFocus()) {
            this.loggedFocusDropPos = false;
            PlayPosition_Status playposition_status = new PlayPosition_Status();
            playposition_status.timePosition = playposition.getTimePosition().getTimeInSeconds();
            playposition_status.totalPlayTime = playposition.getTotalPlayTime().getTimeInSeconds();
            playposition_status.attributes.variableBitRateActive = playposition.isVariableBitRate();
            this.moduleFsg.getBAPFunctionPropertyFSG(52).sendStatusIfChanged(playposition_status);
        } else {
            if (!this.loggedFocusDropPos && playposition != null) {
                this.loggedFocusDropPos = true;
                com.luka.carplay.framework.Log.i("CoverArt",
                    "BAP playPosition deferred: TerminalMode not in audio focus ("
                    + playposition.getTimePosition().getTimeInSeconds() + "/"
                    + playposition.getTotalPlayTime().getTimeInSeconds() + "s)");
            }
            this.logChannel
                .log(
                    10000000,
                    "[AppConnectorTerminalMode#updatePlayPosition] application not in focus; don't send playPosition"
                );
        }
    }
}
