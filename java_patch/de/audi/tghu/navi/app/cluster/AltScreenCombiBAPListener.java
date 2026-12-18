package de.audi.tghu.navi.app.cluster;

import com.luka.carplay.core.AltScreenModule;
import com.luka.carplay.framework.Log;
import com.luka.carplay.rgd.GatedCombiService;

import de.audi.atip.log.LogChannel;
import de.audi.atip.mmicombi.IViewSizeManager;
import de.audi.tghu.command.ICommandListFactory;
import de.audi.tghu.navi.app.NavigationEnv;
import de.audi.tghu.navi.app.OperationManager;
import de.audi.tghu.navi.app.SpeechManager;
import de.audi.tghu.navi.app.audio.AudioStateMachine;
import de.audi.tghu.navi.app.map.MapManager;

/**
 * Stock BAP boundary for CarPlay KDK composition and the steering-wheel roller.
 *
 * The instrument cluster sends wheel rotation as Navigation BAP MapScale.steps.
 * Stock CombiBAPListener.setMapScale() applies it to mapKombi via
 * activeContext.increment(400476, steps).  While altScreen owns the cluster we
 * translate the signed step to CarPlay's virtual knob and acknowledge the BAP
 * request with the unchanged native scale.  Outside altScreen, the stock method
 * runs unchanged.
 */
public final class AltScreenCombiBAPListener extends CombiBAPListener {
    public AltScreenCombiBAPListener(
        ClusterService service,
        LogChannel logChannel,
        NavigationEnv env,
        SpeechManager speechManager,
        OperationManager operationManager,
        AudioStateMachine audioStateMachine,
        MapManager mapManager,
        ICommandListFactory commandListFactory,
        IViewSizeManager viewSizeManager
    ) {
        super(
            service,
            logChannel,
            env,
            speechManager,
            operationManager,
            audioStateMachine,
            mapManager,
            commandListFactory,
            viewSizeManager
        );
    }

    /** Apply the accepted stock state before its Status acknowledgement. This boundary
     * also covers internal supplementary visibility changes and initial Status replay,
     * which bypass the two-argument BAP request setter. */
    protected void updateMapVisibility() {
        com.luka.carplay.cluster.ClusterLayerController.onVcVisibility(this.supplementaryMapViewVisible);
        super.updateMapVisibility();
    }

    public void setMapPresentation(boolean largeMapView, boolean leftMenu, boolean rightMenu) {
        com.luka.carplay.cluster.ClusterLayerController.onVcPresentation(largeMapView);
        super.setMapPresentation(largeMapView, leftMenu, rightMenu);
    }

    public void setMapColor(int color) {
        if (!AltScreenModule.isClusterMapActive()) {
            super.setMapColor(color);
        } else if (combiservice instanceof GatedCombiService) {
            ((GatedCombiService)combiservice).selectClusterMapColor(color);
        } else {
            Log.w("NativeBAP", "cluster color requested without a navigation service");
        }
    }

    /* US/EU sends this before setMapView; stock can change Google's disabled state here. */
    public void mapViewChanged(boolean changed) {
        if (!AltScreenModule.isClusterMapActive()) super.mapViewChanged(changed);
    }

    public void setMapView(int view, int supplementary) {
        if (!AltScreenModule.isClusterMapActive()) {
            super.setMapView(view, supplementary);
            return;
        }
        // Only the supplementary half of FctID 44 belongs to the HU on a phone-rendered map.
        if (supplementaryMapView != supplementary) {
            supplementaryMapView = supplementary;
            clusterservice.setSupplementaryMap(getSupplementaryMapView(), supplementaryMapViewVisible);
        }
        updateMapView();
    }

    public void setMapScale(int steps) {
        if (AltScreenModule.isClusterMapActive()) {
            AltScreenModule.consumeSteeringWheelScale(steps);
            /* Complete the BAP SetGet with the unchanged native-map status. */
            this.updateMapScale();
            return;
        }
        super.setMapScale(steps);
    }

    public void setMapScaleSetting(int setting) {
        if (AltScreenModule.isClusterMapActive()) {
            /* This is autoZoom, not the steering-wheel OK key.  Do not mutate
             * the hidden Audi map; setMapScale() sends the one Status ACK. */
            return;
        }
        super.setMapScaleSetting(setting);
    }
}
