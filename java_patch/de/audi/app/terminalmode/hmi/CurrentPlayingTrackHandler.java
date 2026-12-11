/*
 * MMI Entertainment Drawer / bottom Now Playing bar handler for TerminalMode.
 *
 * Replaces stock de.audi.app.terminalmode.hmi.CurrentPlayingTrackHandler (identical
 * across US MU1316, EU MU1329, CN MU1003, CN MU1404) so that when CarPlay streams
 * audio, the MMI bottom bar and pull-down Entertainment Drawer title (model 3200025)
 * show the live incoming audio format prefix ([2.0], [5.1], or [5.1.2]).
 *
 * Virtual Cockpit BAP (TerminalModeBapCombi) listens directly to TrackDataChangedEvent
 * and is unaffected. Empty titles stay empty so stock visibility conditions
 * (evalCond3200015 / evalCond3200016) remain intact.
 *
 * Java 1.4 / Foundation 1.1 compatible.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package de.audi.app.terminalmode.hmi;

import com.luka.carplay.tone.SoundProcessingProfiles;
import de.audi.app.terminalmode.IContext;
import de.audi.app.terminalmode.ITerminalModeComponent;
import de.audi.app.terminalmode.events.DefaultEventListener;
import de.audi.app.terminalmode.events.TrackDataChangedEvent;
import de.audi.app.terminalmode.events.TrackPlayPositionEvent;
import de.audi.app.terminalmode.statemachine.IStateHandler;
import de.audi.app.terminalmode.statemachine.Resource;
import de.audi.app.terminalmode.statemachine.ResourceState;
import de.audi.atip.hmi.model.ModelGroup;
import de.audi.atip.hmi.modelaccess.LabelModelApp;
import de.audi.atip.hmi.modelaccess.RangeModelApp;
import de.audi.atip.log.LogChannel;

public class CurrentPlayingTrackHandler extends DefaultEventListener
        implements ITerminalModeComponent, SoundProcessingProfiles.AudioFormatListener {
    private static final String LOGCLASS = "CurrentPlayingTrackHandler";

    private final LogChannel logger;
    private final IContext context;
    private final ModelGroup nowPlayingGroup;
    private final IStateHandler stateHandler;

    private final Object titleLock = new Object();
    private String lastRawTitle = "";
    private String lastDisplayedTitle = "";

    public CurrentPlayingTrackHandler(IContext context, IStateHandler stateHandler) {
        this.context = context;
        this.logger = context.getLogger().hmi();
        this.nowPlayingGroup = new ModelGroup();
        this.stateHandler = stateHandler;
    }

    public void init() {
        this.logger.log(100000000, "[%1.init]", LOGCLASS);
        this.nowPlayingGroup.add(this.context.getLabelModel(3200025));
        this.nowPlayingGroup.add(this.context.getLabelModel(3200027));
        this.nowPlayingGroup.add(this.context.getLabelModel(3200029));
        this.nowPlayingGroup.add(this.context.getLabelModel(3200028));
        this.nowPlayingGroup.add(this.context.getLabelModel(3200030));
        this.nowPlayingGroup.add(this.context.getRangeModel(3200026));
        this.nowPlayingGroup.add(this.context.getChoiceModel(3200068));
        this.context.getEventBus().registerListener(this);
        try {
            SoundProcessingProfiles.ensureBusRegistered();
            SoundProcessingProfiles.setAudioFormatListener(this);
        } catch (Throwable ignored) {}
    }

    public void deinit() {
        this.logger.log(1000000, "[%1.deinit]", LOGCLASS);
        try {
            SoundProcessingProfiles.setAudioFormatListener(null);
        } catch (Throwable ignored) {}
        synchronized (this.titleLock) {
            this.lastRawTitle = "";
            this.lastDisplayedTitle = "";
        }
        this.context.getEventBus().unregisterListener(this);
    }

    public void updateNowPlayingData(TrackDataChangedEvent event) {
        this.logger.log(1000000, "[%1.updateNowPlayingData]", LOGCLASS);
        String rawTitle = (event != null && event.getTitle() != null) ? event.getTitle() : "";
        synchronized (this.titleLock) {
            String formatted = formatTitle(rawTitle, safeAudioBadge());
            this.lastRawTitle = rawTitle;
            this.lastDisplayedTitle = formatted;
            LabelModelApp titleModel = this.context.getLabelModel(3200025);
            if (titleModel != null) {
                titleModel.setText(formatted);
            }
        }
        LabelModelApp albumModel = this.context.getLabelModel(3200027);
        if (albumModel != null) {
            albumModel.setText(event != null ? event.getAlbum() : null);
        }
        LabelModelApp artistModel = this.context.getLabelModel(3200029);
        if (artistModel != null) {
            artistModel.setText(event != null ? event.getArtist() : null);
        }
    }

    public void onAudioFormatChanged(int fmt) {
        synchronized (this.titleLock) {
            if (this.lastRawTitle == null || this.lastRawTitle.length() == 0) {
                return;
            }
            String formatted = formatTitle(this.lastRawTitle, safeAudioBadge());
            if (formatted.equals(this.lastDisplayedTitle)) {
                return;
            }
            this.lastDisplayedTitle = formatted;
            LabelModelApp titleModel = this.context.getLabelModel(3200025);
            if (titleModel != null) {
                titleModel.setText(formatted);
                this.nowPlayingGroup.flush();
            }
        }
    }

    public void updatePlayPosition(TrackPlayPositionEvent event) {
        boolean zeroPos = (event.getPlayTime() == 0 && event.getRemainTime() == 0
            && this.stateHandler.getCurrentState().getStateForResource(Resource.AUDIO_MEDIA).is(ResourceState.NORMAL));
        boolean zeroTotal = (event.getTotalTimeOfTrack() == 0
            && this.stateHandler.getCurrentState().getStateForResource(Resource.AUDIO_MEDIA).is(ResourceState.NORMAL));
        if (zeroPos || zeroTotal) {
            this.context.getChoiceModel(3200068).setValue(0);
        } else {
            this.context.getChoiceModel(3200068).setValue(1);
            this.context.getLabelModel(3200028).setText(event.getRestrictedPlayTimeStr());
            this.context.getLabelModel(3200030).setText(event.getRemainTimeStr());
            RangeModelApp range = this.context.getRangeModel(3200026);
            range.setLimits(0, event.getRestrictedTotalTime(), 1);
            range.setValue(event.getRestrictedPlayTime());
        }
        this.nowPlayingGroup.flush();
    }

    private static String safeAudioBadge() {
        try {
            return SoundProcessingProfiles.formatAudioBadge();
        } catch (Throwable ignored) {
            return "";
        }
    }

    static String formatTitle(String rawTitle, String badge) {
        if (rawTitle == null || rawTitle.length() == 0) {
            return "";
        }
        if (badge == null || badge.length() == 0 || rawTitle.startsWith(badge)) {
            return rawTitle;
        }
        return badge + rawTitle;
    }
}
