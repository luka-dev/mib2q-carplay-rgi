package de.audi.app.terminalmode.statemachine.commands;

import com.luka.carplay.core.CarPlayAudioFocusPolicy;
import de.audi.app.terminalmode.IContext;
import de.audi.app.terminalmode.audio.IAudioManager;
import de.audi.app.terminalmode.device.TMDevice;
import de.audi.app.terminalmode.statemachine.IStateHandler;

public class ReleaseAudioFocus extends AbstractCommand {
    private static final String LOGCLASS = "ReleaseAudioFocus";
    private final IContext context;
    private final IAudioManager audioManager;

    public ReleaseAudioFocus(IContext icontext) {
        super(icontext.getLogger().main(), LOGCLASS, icontext);
        this.context = icontext;
        this.audioManager = icontext.getAudioManager();
    }

    public void execute() {
        this.logger.log(1000000, "[%1.execute]", LOGCLASS);
        if (this.audioManager.hasAudioFocus()) {
            TMDevice activeDevice = this.context.getDeviceManager().getActiveDevice();
            if (isCarPlaySessionLive(this.context, activeDevice)) {
                this.logger.log(
                    1000000,
                    "[%1.execute] holding entertainment audio focus while CarPlay active",
                    LOGCLASS
                );
                this.commandList.commandFinished();
                return;
            }
            if (activeDevice == null || activeDevice.isCarplayDevice()) {
                CarPlayAudioFocusPolicy.onDisconnectRelease(this.context);
            }
            this.audioManager.releaseAudioFocus();
        }
        this.commandList.commandFinished();
    }

    private static boolean isCarPlaySessionLive(IContext ctx, TMDevice activeDevice) {
        if (activeDevice == null || !activeDevice.isCarplayDevice() || !activeDevice.isActive()) {
            return false;
        }
        try {
            IStateHandler stateHandler = (IStateHandler)ctx.get(IStateHandler.class);
            if (stateHandler != null && Boolean.FALSE.equals(stateHandler.getServiceStartedProperty().get())) {
                return false;
            }
        } catch (Throwable ignored) { }
        return true;
    }
}
