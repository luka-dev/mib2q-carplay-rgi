#!/bin/bash
# Compile shipping Java 1.4 sources, then exercise the local transports.
set -euo pipefail
PROJECT_DIR=$(cd "$(dirname "$0")/.." && pwd)
. "$PROJECT_DIR/scripts/java_env.sh"; TEST_JDK=$JAVA8_HOME
# Ignore macOS AppleDouble ._*.jar files in jre/lib/ext on SMB shares.
JAVAC() { "$TEST_JDK/bin/javac" -extdirs "" "$@"; }
JAVA() { "$TEST_JDK/bin/java" -Djava.ext.dirs="" "$@"; }
bash "$PROJECT_DIR/scripts/build_java.sh"
TEST_DIR=$(mktemp -d)
trap 'rm -rf "$TEST_DIR"' EXIT
JAVAC -encoding UTF-8 -cp "$PROJECT_DIR/build/carplay_hook.jar" \
    -d "$TEST_DIR" "$PROJECT_DIR/tests/CoverArtClearTest.java"
JAVA -cp "$TEST_DIR:$PROJECT_DIR/build/carplay_hook.jar" CoverArtClearTest
JAVAC -encoding UTF-8 \
    -cp "$PROJECT_DIR/build/carplay_hook.jar:$PROJECT_DIR/java_stock/US_MU1316_lsd.jar:$OSGI_CP" \
    -d "$TEST_DIR" "$PROJECT_DIR/tests/TransportDevicePolicyTest.java" \
    "$PROJECT_DIR/tests/AudioLatencyPatchTest.java" \
    "$PROJECT_DIR/tests/SDSCombiPatchTest.java" \
    "$PROJECT_DIR/tests/NowPlayingClearTest.java" \
    "$PROJECT_DIR/tests/CoverArtStockChainTest.java" \
    "$PROJECT_DIR/tests/CarPlaySettingsAvailabilityTest.java" \
    "$PROJECT_DIR/tests/SoundControlAvailabilityTest.java" \
    "$PROJECT_DIR/tests/SoundProcessingPersistTest.java" \
    "$PROJECT_DIR/tests/SoundProcessingProfilesTest.java" \
    "$PROJECT_DIR/tests/CarPlaySettingsJumpTest.java" \
    "$PROJECT_DIR/tests/HuTimePresentationTest.java" \
    "$PROJECT_DIR/tests/NativeRouteStopTest.java" \
    "$PROJECT_DIR/tests/VehicleFuelSearchTest.java" \
    "$PROJECT_DIR/tests/GatedPhoneCallTest.java" \
    "$PROJECT_DIR/tests/CockpitContactNameTest.java" \
    "$PROJECT_DIR/tests/CarPlayBtProfileGuardTest.java" \
    "$PROJECT_DIR/tests/CarPlayWlanGuardTest.java" \
    "$PROJECT_DIR/tests/SeekHoldTest.java" \
    "$PROJECT_DIR/tests/ObexAuthSuppressionTest.java"
for variant in us eu cn cn1301 cn1404; do
    extra_stock=""
    case "$variant" in
        us) patch=carplay_hook.jar; stock=US_MU1316_lsd.jar ;;
        eu) patch=carplay_hook.jar; stock=EU_MU1329_lsd.jar ;;
        cn) patch=carplay_hook_cn.jar; stock=CN_MU1003_lsd.jar ;;
        # CN_MU1301_lsd.jar is lsd.jxe-only (no app.img in #99); it shadows all
        # 30,348 lsd.jxe classes while CN_MU1003 supplies only app.img OSGi
        # bundle classes referenced by host reflection (e.g. AbstractBAPDiagnosisConnectorFSG).
        cn1301) patch=carplay_hook_cn.jar; stock=CN_MU1301_lsd.jar; extra_stock=":$PROJECT_DIR/java_stock/CN_MU1003_lsd.jar" ;;
        cn1404) patch=carplay_hook_cn.jar; stock=CN_MU1404_lsd.jar ;;
    esac
    stock_cp="$PROJECT_DIR/java_stock/$stock$extra_stock"
    # Real reconstructed J9 stock code uses the same isolated verifier
    # exception as the existing stock chain tests. Shipping output targets 1.4.
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        TransportDevicePolicyTest
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        AudioLatencyPatchTest
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        SDSCombiPatchTest
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        NowPlayingClearTest
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        CoverArtStockChainTest
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        CarPlaySettingsAvailabilityTest
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        SoundControlAvailabilityTest
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        SoundProcessingPersistTest
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        SoundProcessingProfilesTest
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        CarPlaySettingsJumpTest
    JAVA \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        HuTimePresentationTest
    JAVA \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        com.luka.carplay.rgd.NativeRouteStopTest
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        com.luka.carplay.core.VehicleFuelSearchTest
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        GatedPhoneCallTest
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        com.luka.carplay.telephony.CockpitContactNameTest
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        CarPlayBtProfileGuardTest
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        CarPlayWlanGuardTest
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        ObexAuthSuppressionTest
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$stock_cp:$OSGI_CP" \
        SeekHoldTest
done
mkdir -p "$TEST_DIR/mode-gate-stock" "$TEST_DIR/mode-gate"
JAVAC -encoding UTF-8 -cp "$PROJECT_DIR/java_stock/US_MU1316_lsd.jar:$OSGI_CP" \
    -d "$TEST_DIR/mode-gate-stock" "$PROJECT_DIR/tests/CarPlayStartModeStockControlTest.java"
for stock in US_MU1316_lsd.jar EU_MU1329_lsd.jar CN_MU1003_lsd.jar CN_MU1301_lsd.jar CN_MU1404_lsd.jar; do
    extra_stock=""
    if [ "$stock" = "CN_MU1301_lsd.jar" ]; then
        extra_stock=":$PROJECT_DIR/java_stock/CN_MU1003_lsd.jar"
    fi
    JAVA -Xverify:none \
        -cp "$TEST_DIR/mode-gate-stock:$PROJECT_DIR/java_stock/$stock$extra_stock:$OSGI_CP" \
        CarPlayStartModeStockControlTest
done
JAVAC -encoding UTF-8 \
    -cp "$PROJECT_DIR/build/carplay_hook.jar:$PROJECT_DIR/java_stock/US_MU1316_lsd.jar:$OSGI_CP" \
    -d "$TEST_DIR/mode-gate" "$PROJECT_DIR/tests/CarPlayStartModeGateTest.java"
for variant in us eu cn cn1301 cn1404; do
    extra_stock=""
    case "$variant" in
        us) patch=carplay_hook.jar; stock=US_MU1316_lsd.jar ;;
        eu) patch=carplay_hook.jar; stock=EU_MU1329_lsd.jar ;;
        cn) patch=carplay_hook_cn.jar; stock=CN_MU1003_lsd.jar ;;
        cn1301) patch=carplay_hook_cn.jar; stock=CN_MU1301_lsd.jar; extra_stock=":$PROJECT_DIR/java_stock/CN_MU1003_lsd.jar" ;;
        cn1404) patch=carplay_hook_cn.jar; stock=CN_MU1404_lsd.jar ;;
    esac
    echo "Start mode gate: $variant"
    JAVA -Xverify:none \
        -cp "$TEST_DIR/mode-gate:$PROJECT_DIR/build/$patch:$PROJECT_DIR/java_stock/$stock$extra_stock:$OSGI_CP" \
        CarPlayStartModeGateTest
done
JAVAC -encoding UTF-8 -cp "$PROJECT_DIR/build/carplay_hook.jar:$PROJECT_DIR/java_stock/US_MU1316_lsd.jar:$OSGI_CP" \
    -d "$TEST_DIR" "$PROJECT_DIR/tests/AppLinksPresetTest.java"
for variant in us eu cn cn1301 cn1404; do
    case "$variant" in
        us) patch=carplay_hook.jar; stock=US_MU1316_lsd.jar ;;
        eu) patch=carplay_hook.jar; stock=EU_MU1329_lsd.jar ;;
        cn) patch=carplay_hook_cn.jar; stock=CN_MU1003_lsd.jar ;;
        cn1301) patch=carplay_hook_cn.jar; stock=CN_MU1301_lsd.jar ;;
        cn1404) patch=carplay_hook_cn.jar; stock=CN_MU1404_lsd.jar ;;
    esac
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$PROJECT_DIR/java_stock/$stock:$OSGI_CP" \
        AppLinksPresetTest
done
bash "$PROJECT_DIR/tests/test_applinks_persistence.sh"
JAVAC -encoding UTF-8 -cp "$PROJECT_DIR/build/carplay_hook.jar" -d "$TEST_DIR" \
    "$PROJECT_DIR/tests/CarplayBusTransportTest.java" \
    "$PROJECT_DIR/tests/RendererServerTransportTest.java" \
    "$PROJECT_DIR/tests/RendererRerouteTransportTest.java" \
    "$PROJECT_DIR/tests/TouchpadControllerTest.java" \
    "$PROJECT_DIR/tests/CarPlayAutoPlayTest.java" \
    "$PROJECT_DIR/tests/CarPlayMusicReturnTest.java" \
    "$PROJECT_DIR/tests/CarPlayMusicAppTest.java" \
    "$PROJECT_DIR/tests/CarPlayWakeResumeTest.java"
JAVA -cp "$TEST_DIR:$PROJECT_DIR/build/carplay_hook.jar" TouchpadControllerTest
JAVA -cp "$TEST_DIR:$PROJECT_DIR/build/carplay_hook.jar:$PROJECT_DIR/java_stock/US_MU1316_lsd.jar:$OSGI_CP" \
    com.luka.carplay.core.CarPlayAutoPlayTest
JAVA -cp "$TEST_DIR:$PROJECT_DIR/build/carplay_hook.jar:$PROJECT_DIR/java_stock/US_MU1316_lsd.jar:$OSGI_CP" \
    com.luka.carplay.core.CarPlayMusicReturnTest
JAVA -cp "$TEST_DIR:$PROJECT_DIR/build/carplay_hook.jar:$PROJECT_DIR/java_stock/US_MU1316_lsd.jar:$OSGI_CP" \
    com.luka.carplay.core.CarPlayMusicAppTest
JAVA -cp "$TEST_DIR:$PROJECT_DIR/build/carplay_hook.jar:$PROJECT_DIR/java_stock/US_MU1316_lsd.jar:$OSGI_CP" \
    com.luka.carplay.core.CarPlayWakeResumeTest
JAVA -cp "$TEST_DIR:$PROJECT_DIR/build/carplay_hook.jar" com.luka.carplay.bus.CarplayBusTransportTest
JAVA -cp "$TEST_DIR:$PROJECT_DIR/build/carplay_hook.jar" com.luka.carplay.rgd.RendererServerTransportTest
JAVAC -encoding UTF-8 -cp "$PROJECT_DIR/build/carplay_hook.jar:$PROJECT_DIR/java_stock/US_MU1316_lsd.jar" \
    -d "$TEST_DIR" "$PROJECT_DIR/tests/ConsoleKeyCarPlayTest.java" \
    "$PROJECT_DIR/tests/StartupKeyFilterTest.java" \
    "$PROJECT_DIR/tests/MediaSourceCarPlayTest.java" \
    "$PROJECT_DIR/tests/SourceSelectionAudioTest.java" \
    "$PROJECT_DIR/tests/CarPlaySettingsSocketTest.java"
JAVA -cp "$TEST_DIR:$PROJECT_DIR/build/carplay_hook.jar:$PROJECT_DIR/java_stock/US_MU1316_lsd.jar" \
    ConsoleKeyCarPlayTest
JAVA -cp "$TEST_DIR:$PROJECT_DIR/build/carplay_hook.jar:$PROJECT_DIR/java_stock/US_MU1316_lsd.jar" \
    com.luka.carplay.bus.CarPlaySettingsSocketTest
JAVAC -encoding UTF-8 -cp "$PROJECT_DIR/build/carplay_hook.jar:$PROJECT_DIR/java_stock/US_MU1316_lsd.jar:$OSGI_CP" \
    -d "$TEST_DIR" "$PROJECT_DIR/tests/VehicleDataEncodingTest.java" \
    "$PROJECT_DIR/tests/StockPopup.java" "$PROJECT_DIR/tests/DestinationSharingTest.java"
JAVA -cp "$TEST_DIR:$PROJECT_DIR/build/carplay_hook.jar:$PROJECT_DIR/java_stock/US_MU1316_lsd.jar" \
    com.luka.carplay.core.VehicleDataEncodingTest
for variant in us eu cn cn1301 cn1404; do
    extra_stock=""
    case "$variant" in
        us) patch=carplay_hook.jar; stock=US_MU1316_lsd.jar ;;
        eu) patch=carplay_hook.jar; stock=EU_MU1329_lsd.jar ;;
        cn) patch=carplay_hook_cn.jar; stock=CN_MU1003_lsd.jar ;;
        cn1301) patch=carplay_hook_cn.jar; stock=CN_MU1301_lsd.jar; extra_stock=":$PROJECT_DIR/java_stock/CN_MU1003_lsd.jar" ;;
        cn1404) patch=carplay_hook_cn.jar; stock=CN_MU1404_lsd.jar ;;
    esac
    JAVA -Xverify:none \
        -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$PROJECT_DIR/java_stock/$stock$extra_stock:$OSGI_CP" \
        com.luka.carplay.core.DestinationSharingTest
done
JAVAC -encoding UTF-8 -cp "$PROJECT_DIR/build/carplay_hook.jar:$PROJECT_DIR/java_stock/US_MU1316_lsd.jar" \
    -d "$TEST_DIR" "$PROJECT_DIR/tests/UpmixSettingTest.java"
JAVA -cp "$TEST_DIR:$PROJECT_DIR/build/carplay_hook.jar:$PROJECT_DIR/java_stock/US_MU1316_lsd.jar" \
    com.luka.carplay.core.UpmixSettingTest
for variant in us eu cn cn1301 cn1404; do
    case "$variant" in
        us) patch=carplay_hook.jar; stock=US_MU1316_lsd.jar ;;
        eu) patch=carplay_hook.jar; stock=EU_MU1329_lsd.jar ;;
        cn) patch=carplay_hook_cn.jar; stock=CN_MU1003_lsd.jar ;;
        cn1301) patch=carplay_hook_cn.jar; stock=CN_MU1301_lsd.jar ;;
        cn1404) patch=carplay_hook_cn.jar; stock=CN_MU1404_lsd.jar ;;
    esac
    JAVA -Xverify:none -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$PROJECT_DIR/java_stock/$stock:$OSGI_CP" \
        com.luka.carplay.input.StartupKeyFilterTest
    JAVA -Xverify:none -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$PROJECT_DIR/java_stock/$stock:$OSGI_CP" \
        com.luka.carplay.input.MediaSourceCarPlayTest
    JAVA -Xverify:none -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$PROJECT_DIR/java_stock/$stock:$OSGI_CP" \
        com.luka.carplay.input.SourceSelectionAudioTest
    echo "Renderer reroute transport: $variant"
    JAVA -cp "$TEST_DIR:$PROJECT_DIR/build/$patch:$PROJECT_DIR/java_stock/$stock" \
        com.luka.carplay.rgd.RendererRerouteTransportTest
done

# AltScreen startup scenarios and the context-switch race.
STOCK_JAR="$PROJECT_DIR/java_stock/US_MU1316_lsd.jar"
mkdir -p "$TEST_DIR/nav-init"
JAVAC -encoding UTF-8 \
    -cp "$PROJECT_DIR/build/carplay_hook.jar:$STOCK_JAR" \
    -d "$TEST_DIR/nav-init" \
    "$PROJECT_DIR/tests/AltScreenStartupTest.java" \
    "$PROJECT_DIR/tests/AltScreenContextRaceTest.java"
for scenario in cold warm stop bounce-loss fpk-no-rate; do
    JAVA \
        -cp "$TEST_DIR/nav-init:$PROJECT_DIR/build/carplay_hook.jar:$STOCK_JAR" \
        com.luka.carplay.core.AltScreenStartupTest "$scenario"
done
for variant in us eu cn cn1301 cn1404; do
    case "$variant" in
        us) patch=carplay_hook.jar; stock=US_MU1316_lsd.jar ;;
        eu) patch=carplay_hook.jar; stock=EU_MU1329_lsd.jar ;;
        cn) patch=carplay_hook_cn.jar; stock=CN_MU1003_lsd.jar ;;
        cn1301) patch=carplay_hook_cn.jar; stock=CN_MU1301_lsd.jar ;;
        cn1404) patch=carplay_hook_cn.jar; stock=CN_MU1404_lsd.jar ;;
    esac
    echo "Context regressions: $variant"
    for scenario in stop change peer readiness reconnect direct target-error rate-error stock-error bounce-error drift; do
        JAVA \
            -cp "$TEST_DIR/nav-init:$PROJECT_DIR/build/$patch:$PROJECT_DIR/java_stock/$stock" \
            com.luka.carplay.core.AltScreenContextRaceTest "$scenario"
    done
done
# Real AltScreen module + control reader/writer; substitute only the socket.
mkdir -p "$TEST_DIR/altctl"
JAVAC -encoding UTF-8 -cp "$PROJECT_DIR/build/carplay_hook.jar:$STOCK_JAR" -d "$TEST_DIR/altctl" \
    "$PROJECT_DIR/tests/AltscreenControlTransportTest.java"
for variant in us eu cn cn1301 cn1404; do
    case "$variant" in
        us) patch=carplay_hook.jar; stock=US_MU1316_lsd.jar ;;
        eu) patch=carplay_hook.jar; stock=EU_MU1329_lsd.jar ;;
        cn) patch=carplay_hook_cn.jar; stock=CN_MU1003_lsd.jar ;;
        cn1301) patch=carplay_hook_cn.jar; stock=CN_MU1301_lsd.jar ;;
        cn1404) patch=carplay_hook_cn.jar; stock=CN_MU1404_lsd.jar ;;
    esac
    JAVA -cp "$TEST_DIR/altctl:$PROJECT_DIR/build/$patch:$PROJECT_DIR/java_stock/$stock" \
        com.luka.carplay.core.AltscreenControlTransportTest
done

# Exercise the actual lifecycle worker against controllable external modules.
mkdir -p "$TEST_DIR/lifecycle"
JAVAC -encoding UTF-8 -cp "$PROJECT_DIR/build/carplay_hook.jar:$STOCK_JAR" -d "$TEST_DIR/lifecycle" \
    "$PROJECT_DIR/java_patch/com/luka/carplay/core/CarPlayApp.java" \
    "$PROJECT_DIR/java_patch/com/luka/carplay/core/Module.java" \
    "$PROJECT_DIR/tests/CarPlayAppLifecycleTest.java" \
    "$PROJECT_DIR/tests/stubs/app-lifecycle/com/luka/carplay/core/LifecycleFixtures.java" \
    "$PROJECT_DIR/tests/stubs/app-lifecycle/com/luka/carplay/connectivity/CarPlaySettingsUi.java" \
    "$PROJECT_DIR/tests/stubs/app-lifecycle/com/luka/carplay/bus/CarplayBus.java" \
    "$PROJECT_DIR/tests/stubs/app-lifecycle/com/luka/carplay/framework/Log.java" \
    "$PROJECT_DIR/tests/stubs/app-lifecycle/com/luka/carplay/input/ConsoleKeyCarPlay.java" \
    "$PROJECT_DIR/tests/stubs/app-lifecycle/com/luka/carplay/input/CursorPad.java" \
    "$PROJECT_DIR/tests/stubs/app-lifecycle/com/luka/carplay/pdc/PdcSmallStageGuard.java" \
    "$PROJECT_DIR/tests/stubs/app-lifecycle/de/audi/app/terminalmode/IContext.java" \
    "$PROJECT_DIR/tests/stubs/app-lifecycle/de/audi/atip/base/IFrameworkAccess.java"
for scenario in publication during-start replug failure bounce; do
    JAVA -cp "$TEST_DIR/lifecycle:$STOCK_JAR" com.luka.carplay.core.CarPlayAppLifecycleTest "$scenario"
done

# Parking resource policy also uses the freshly built shipping JAR.
bash "$PROJECT_DIR/scripts/test_pdc.sh"
