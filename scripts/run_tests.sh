#!/bin/sh
# Host-side tests for the shipping hook.  The APAC decoder port has its own
# suite (`make -C apac_decoder check`); this runs what lives under hook/.
#
# The integration test needs a live session capture, which is never committed.
# Without one it skips, so this script is safe to run anywhere.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT

printf '%-32s ' spatial_downmix_test
cc -std=c99 -O2 -Wall -Wextra -Werror -Ihook \
    tests/spatial_downmix_test.c hook/audio/spatial_downmix.c -lm -o "$OUT/downmix"
"$OUT/downmix" && echo OK

printf '%-32s ' stereo_upmix_test
cc -std=gnu99 -O2 -Wall -Wextra -Werror -pedantic -Ihook \
    -DSPA_STEREO_UPMIX_TESTING \
    tests/stereo_upmix_test.c hook/audio/stereo_upmix.c \
    hook/audio/scene_engine_math.c hook/audio/scene_clusters.c hook/audio/scene_engine.c hook/audio/scene_mask.c hook/audio/scene_voc.c \
    hook/audio/scene_mask_worker.c -lm -lpthread -o "$OUT/upmix"
"$OUT/upmix"

printf '%-32s ' scene_centre_test
cc -std=gnu99 -O2 -ffp-contract=off -Wall -Wextra -Werror -pedantic -Ihook \
    tests/scene_centre_test.c hook/audio/scene_engine_math.c hook/audio/scene_clusters.c hook/audio/scene_engine.c \
    -lm -o "$OUT/centre"
"$OUT/centre"

printf '%-32s ' rt_upmix_guard_test
cc -std=c99 -O2 -Wall -Wextra -Werror -pedantic -Ihook \
    tests/rt_upmix_guard_test.c -o "$OUT/rtguard"
"$OUT/rtguard"

printf '%-32s ' buffered_pcm_switch_test
cc -std=c99 -O2 -Wall -Wextra -Werror -pedantic -Ihook \
    tests/buffered_pcm_switch_test.c hook/audio/spatial_downmix.c \
    hook/audio/stereo_upmix.c \
    hook/audio/scene_engine_math.c hook/audio/scene_clusters.c hook/audio/scene_engine.c hook/audio/scene_mask.c hook/audio/scene_voc.c \
    -lm -o "$OUT/switch"
"$OUT/switch"

printf '%-32s ' aac_bridge_init_test
cc -std=gnu99 -O1 -g -Wall -Wextra -Werror -Ihook \
    tests/aac_bridge_init_test.c -lpthread -ldl -o "$OUT/aac_bridge_init"
"$OUT/aac_bridge_init"

printf '%-32s ' media_route_test
cc -std=c99 -O2 -Wall -Wextra -Werror -pedantic -Ihook \
    tests/media_route_test.c -lpthread -o "$OUT/media_route"
"$OUT/media_route"

printf '%-32s ' pcm_io_test
cc -std=c99 -O2 -Wall -Wextra -Werror -pedantic -Ihook \
    tests/pcm_io_test.c -o "$OUT/pcm_io"
"$OUT/pcm_io"

printf '%-32s ' media_transport_test
cc -std=c99 -O2 -Wall -Wextra -Werror -pedantic -Ihook \
    tests/media_transport_test.c -o "$OUT/media_transport"
"$OUT/media_transport"

printf '%-32s ' receiver_wait_test
cc -std=c99 -O2 -Wall -Wextra -Werror -pedantic -Ihook \
    tests/receiver_wait_test.c -lpthread -o "$OUT/receiver_wait"
"$OUT/receiver_wait"

printf '%-32s ' ap_status_test
cc -std=c99 -O2 -Wall -Wextra -Werror -pedantic -Ihook/framework \
    tests/test_ap_status.c -o "$OUT/ap_status"
"$OUT/ap_status"

printf '%-32s ' paired_screen_crypto_test
cc -std=c99 -O2 -Wall -Wextra -Werror -pedantic -Ihook \
    tests/paired_screen_crypto_test.c -o "$OUT/paired_screen_crypto"
"$OUT/paired_screen_crypto"

printf '%-32s ' wireless_peer_health_test
cc -std=c99 -O2 -Wall -Wextra -Werror -pedantic \
    tests/wireless_peer_health_test.c -o "$OUT/wireless_health"
"$OUT/wireless_health"

printf '%-32s ' wireless_now_playing_test
cc -std=c99 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined \
    wireless/receiver_bridge/test_now_playing.c -o "$OUT/now_playing"
"$OUT/now_playing"

printf '%-32s ' airplay_listener_test
cc -std=c99 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined \
    wireless/receiver_bridge/test_airplay_listener.c -o "$OUT/airplay_listener"
"$OUT/airplay_listener"

printf '%-32s ' audio_interposer_test
sh scripts/test_audio_interposers.sh

printf '%-32s ' http210_composition_test
cc -std=gnu99 -O1 -Wall -Wextra -Werror -Ihook \
    tests/http210_composition_test.c -o "$OUT/http210_composition"
"$OUT/http210_composition"
cc -std=gnu99 -O1 -Wall -Wextra -Werror -DMHI2Q_HTTP210_LAB -Ihook \
    tests/http210_composition_test.c -o "$OUT/http210_lab_composition"
"$OUT/http210_lab_composition"

printf '%-32s ' stock210_profile_test
cc -std=gnu99 -O1 -Wall -Wextra -Werror -Ihook \
    tests/stock210_profile_test.c -o "$OUT/stock210_profile"
"$OUT/stock210_profile" tests/fixtures/airplay210_cn_k1004.profile

printf '%-32s ' aac_fifo_test
cc -std=c99 -O2 -Wall -Wextra -Werror -pedantic -Ihook \
    tests/aac_fifo_test.c -o "$OUT/aac_fifo"
"$OUT/aac_fifo"

printf '%-32s ' apap_lifecycle_test
cc -std=c99 -O2 -Wall -Wextra -Werror -pedantic -Ihook \
    tests/apap_lifecycle_test.c hook/audio/apap_lifecycle.c \
    -o "$OUT/apap_lifecycle"
"$OUT/apap_lifecycle"

printf '%-32s ' soundcheck_test
cc -std=c99 -O2 -Wall -Wextra -Werror -pedantic -Ihook \
    tests/soundcheck_test.c hook/audio/soundcheck.c -lm \
    -o "$OUT/soundcheck"
"$OUT/soundcheck"

printf '%-32s ' coverart_safety_test
cc -std=c99 -O2 -Wall -Wextra -Werror -pedantic -Ihook \
    tests/coverart_safety_test.c hook/coverart/jpeg_safety.c \
    -o "$OUT/coverart_safety"
"$OUT/coverart_safety"

printf '%-32s ' wireless_semantic_test
cc -std=gnu99 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
    wireless/receiver_bridge/test_semantic_delivery.c -o "$OUT/semantic_delivery"
"$OUT/semantic_delivery"
cc -std=gnu99 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
    wireless/receiver_bridge/test_si_state_publisher.c -lpthread -o "$OUT/si_state_publisher"
"$OUT/si_state_publisher"
if [ "$(uname)" = Darwin ]; then SEM_STRIP=-Wl,-dead_strip; else SEM_STRIP=-Wl,--gc-sections; fi
cc -std=gnu99 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
    -ffunction-sections -fdata-sections \
    tests/wireless_iap2_semantic_test.c hook/coverart/coverart_stream.c \
    hook/framework/iap2_protocol.c -lpthread $SEM_STRIP -o "$OUT/wireless_semantic"
"$OUT/wireless_semantic"
printf '%-32s ' si_guard_layout_test
python3 wireless/si/test_si_guard_layout.py

printf '%-32s ' file_mfi_shim_test
OPENSSL_HINT="$(brew --prefix openssl 2>/dev/null || true)"
if [ -n "$OPENSSL_HINT" ] && [ -d "$OPENSSL_HINT/include/openssl" ]; then
    OPENSSL_CPPFLAGS="-I$OPENSSL_HINT/include"
    OPENSSL_LDFLAGS="-L$OPENSSL_HINT/lib"
elif [ -d /usr/include/openssl ]; then
    OPENSSL_CPPFLAGS=""
    OPENSSL_LDFLAGS=""
else
    echo "missing OpenSSL headers for file_mfi_shim_test" >&2
    exit 1
fi
export OPENSSL_CONF=/dev/null
openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:1024 \
    -out "$OUT/fm_rsa.pem" 2>/dev/null
openssl req -new -x509 -key "$OUT/fm_rsa.pem" -subj "/CN=MHI2Q file MFi test" \
    -days 1 -sha256 -outform DER -out "$OUT/fm_rsa_cert.der" 2>/dev/null
openssl pkey -in "$OUT/fm_rsa.pem" -outform DER -out "$OUT/fm_rsa_key.der" 2>/dev/null
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 \
    -outform DER -out "$OUT/fm_ec2.der" 2>/dev/null
openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 \
    -outform DER -out "$OUT/fm_rsa2048.der" 2>/dev/null
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-384 \
    -out "$OUT/fm_ec384.pem" 2>/dev/null
openssl req -new -x509 -key "$OUT/fm_ec384.pem" -subj "/CN=MHI2Q P-384 test" \
    -days 1 -sha256 -outform DER -out "$OUT/fm_ec384_cert.der" 2>/dev/null
cc -std=c11 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -Iwireless/daemon/src \
    -c wireless/daemon/src/file_mfi.c -o "$OUT/file_mfi.o"
cc -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-deprecated-declarations \
    -fsanitize=address,undefined $OPENSSL_CPPFLAGS -Iwireless/daemon/src \
    tests/file_mfi_shim_test.c "$OUT/file_mfi.o" \
    $OPENSSL_LDFLAGS -lcrypto -lpthread -ldl -o "$OUT/file_mfi_shim"
if [ -n "$OPENSSL_HINT" ]; then
    if [ -f "$OPENSSL_HINT/lib/libcrypto.dylib" ]; then
        export FILE_MFI_LIBCRYPTO="$OPENSSL_HINT/lib/libcrypto.dylib"
    else
        export FILE_MFI_LIBCRYPTO="$OPENSSL_HINT/lib/libcrypto.so"
    fi
fi
"$OUT/file_mfi_shim" tests/carplay_lab/fixtures/diplay_mfi \
    "$OUT/fm_rsa_key.der" "$OUT/fm_rsa_cert.der" "$OUT/fm_ec2.der" "$OUT/fm_rsa2048.der" \
    "$OUT/fm_ec384_cert.der"
unset FILE_MFI_LIBCRYPTO

printf '%-32s ' file_mfi_hook_test
cc -std=gnu99 -O1 -g -Wall -Wextra -Werror -fPIC \
    -DENABLE_LOGGING=0 -Ihook -Iwireless/daemon/src \
    -c hook/wireless/mfi_file.c -o "$OUT/mfi_file.o"
for symbol in APSMFiPlatform_CreateSignature APSMFiPlatform_CopyCertificate \
    SHA1_Init_compat SHA1_Update_compat SHA1_Final_compat; do
    nm -g "$OUT/mfi_file.o" | grep -q "$symbol\$" || {
        echo "missing hook interposer $symbol" >&2; exit 1; }
done
cc -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-deprecated-declarations -fPIC -shared \
    $OPENSSL_CPPFLAGS tests/file_mfi_hook_stock.c \
    $OPENSSL_LDFLAGS -lcrypto -o "$OUT/libstock_mfi.so"
cc -std=c11 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -DENABLE_LOGGING=0 -DMFI_FILE_TEST_STOCK_LIB \
    -Ihook -Iwireless/daemon/src -c hook/wireless/mfi_file.c -o "$OUT/mfi_file_asan.o"
cc -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-deprecated-declarations \
    -fsanitize=address,undefined $OPENSSL_CPPFLAGS \
    -Ihook -Iwireless/daemon/src tests/file_mfi_hook_test.c \
    "$OUT/mfi_file_asan.o" "$OUT/file_mfi.o" \
    $OPENSSL_LDFLAGS -L"$OUT" -lstock_mfi -Wl,-rpath,"$OUT" -lcrypto -lpthread -ldl \
    -o "$OUT/file_mfi_hook_test"
if [ -n "$OPENSSL_HINT" ]; then
    if [ -f "$OPENSSL_HINT/lib/libcrypto.dylib" ]; then
        export FILE_MFI_LIBCRYPTO="$OPENSSL_HINT/lib/libcrypto.dylib"
    else
        export FILE_MFI_LIBCRYPTO="$OPENSSL_HINT/lib/libcrypto.so"
    fi
fi
export MFI_FILE_STOCK_LIB="$OUT/libstock_mfi.so"
env "CP_MFI_CERT_FILE=$PWD/tests/carplay_lab/fixtures/diplay_mfi/certificate.p7b" \
    "CP_MFI_KEY_FILE=$PWD/tests/carplay_lab/fixtures/diplay_mfi/identity.pk8" \
    "$OUT/file_mfi_hook_test" ec-active
env "CP_MFI_CERT_FILE=$OUT/fm_rsa_cert.der" "CP_MFI_KEY_FILE=$OUT/fm_rsa_key.der" \
    "$OUT/file_mfi_hook_test" rsa-active
env -u CP_MFI_CERT_FILE -u CP_MFI_KEY_FILE "$OUT/file_mfi_hook_test" inactive
env -u CP_MFI_KEY_FILE "CP_MFI_CERT_FILE=$PWD/tests/carplay_lab/fixtures/diplay_mfi/certificate.p7b" \
    "$OUT/file_mfi_hook_test" partial
unset MFI_FILE_STOCK_LIB FILE_MFI_LIBCRYPTO

printf '%-32s ' paired_screen_aead_test
cc -std=c99 -O2 -Wall -Wextra -Werror -pedantic $OPENSSL_CPPFLAGS -Ihook \
    tests/paired_screen_aead_test.c $OPENSSL_LDFLAGS -lcrypto -o "$OUT/paired_screen_aead"
"$OUT/paired_screen_aead"

printf '%-32s ' coverart_stream_test
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Ihook \
    tests/coverart_stream_test.c hook/coverart/coverart_stream.c \
    hook/framework/iap2_protocol.c -o "$OUT/coverart_stream"
"$OUT/coverart_stream"

printf '%-32s ' coverart_pipeline_test
cc -std=gnu99 -O1 -Wall -Wextra -Werror \
    -Wno-unused-parameter -Wno-unused-variable -Wno-unused-but-set-variable \
    -Ihook "-DCOVERART_DIR=\"$OUT/artwork\"" tests/coverart_pipeline_test.c \
    hook/coverart/jpeg_safety.c hook/coverart/coverart_stream.c \
    hook/framework/iap2_protocol.c -lpthread -lz -lm -o "$OUT/coverart_pipeline"
"$OUT/coverart_pipeline"

printf '%-32s ' altscreen_maps_profile_test
cc -std=gnu99 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
    tests/altscreen_maps_profile_test.c -o "$OUT/alt_maps_profile"
"$OUT/alt_maps_profile"

printf '%-32s ' altscreen_av_test
cc -std=gnu99 -O2 -Wall -Wextra -Werror \
    -Wno-unused-variable -Wno-unused-but-set-variable -Ihook \
    tests/altscreen_av_test.c -lpthread -o "$OUT/altscreen_av"
"$OUT/altscreen_av"

for suite in async wire queue_policy control health_wire negotiation idle_clock control_wire policy; do
    printf '%-32s ' "altscreen_${suite}_test"
    cc -std=gnu99 -O1 -Wall -Wextra -Werror -Wno-unused-variable \
        -Ihook -Icommon "tests/altscreen_${suite}_test.c" altscreen_render/frame_io.c \
        -lpthread -o "$OUT/alt_$suite"
    "$OUT/alt_$suite"
done
printf '%-32s ' altscreen_command_policy_test
cc -std=gnu99 -O1 -Wall -Wextra -Werror tests/altscreen_command_policy_test.c -o "$OUT/alt_command_policy"
"$OUT/alt_command_policy"
if [ "$(uname)" = Darwin ]; then CMD_STRIP=-Wl,-dead_strip; else CMD_STRIP=-Wl,--gc-sections; fi
for suite in worker reversal age refresh night; do
    cc -std=gnu99 -O1 -Wall -Wextra -Werror -Wno-unused-variable -Wno-unused-function -Wno-unused-parameter \
        -Wno-unused-but-set-variable -ffunction-sections -fdata-sections -Ihook -Icommon \
        "tests/altscreen_command_${suite}_test.c" "$CMD_STRIP" -lpthread -lm -ldl -o "$OUT/alt_command_$suite"
    "$OUT/alt_command_$suite"
done
printf '%-32s ' altscreen_deadline_test
cc -std=gnu99 -O1 -Wall -Wextra -Werror -Wno-unused-variable -Ihook \
    tests/altscreen_deadline_test.c -lpthread -o "$OUT/alt_deadline"
"$OUT/alt_deadline"
cc -std=gnu99 -O1 -Wall -Wextra -Werror -Ihook tests/altscreen_recovery_test.c -o "$OUT/alt_recovery"
"$OUT/alt_recovery"
cc -std=gnu99 -O1 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-variable -Ihook \
    tests/altscreen_io_batch_test.c -lpthread -o "$OUT/alt_io_batch"
"$OUT/alt_io_batch"
cc -std=gnu99 -O1 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-variable \
    -Icommon -Itoolchain/qnx65-abi/include/OMX tests/altscreen_mailbox_test.c -lpthread -o "$OUT/alt_mailbox"
"$OUT/alt_mailbox"

printf '%-32s ' altscreen_pace_trace_test
cc -std=c99 -O2 -Wall -Wextra -Werror tests/altscreen_pace_trace_test.c -o "$OUT/alt_pace"
"$OUT/alt_pace"

printf '%-32s ' alt_receiver_io_test
cc -std=gnu99 -O2 -Wall -Wextra -Werror tests/alt_receiver_io_test.c -lpthread -o "$OUT/alt_receiver_io"
"$OUT/alt_receiver_io"

printf '%-32s ' alt_receiver_runtime_test
cc -std=gnu99 -O2 -Wall -Wextra -Werror -Ihook \
    tests/alt_receiver_runtime_test.c -lpthread -o "$OUT/alt_receiver_runtime"
"$OUT/alt_receiver_runtime"

printf '%-32s ' h264_sps_test
cc -std=gnu99 -O1 -Wall -Wextra -Werror -Ialtscreen_render \
    tests/h264_sps_test.c -o "$OUT/h264_sps"
"$OUT/h264_sps"

printf '%-32s ' altscreen_sink_test
cc -std=gnu99 -O1 -Wall -Wextra -Werror \
    -Wno-unused-parameter -Wno-unused-variable -Wno-sign-compare \
    -Itoolchain/qnx65-abi/include/OMX -Icommon \
    tests/altscreen_sink_test.c -lpthread -o "$OUT/altscreen_sink"
"$OUT/altscreen_sink"

printf '%-32s ' altscreen_worker_test
cc -std=gnu99 -O1 -Wall -Wextra -Werror \
    -Icommon tests/altscreen_worker_test.c altscreen_render/frame_io.c \
    -lpthread -o "$OUT/altscreen_worker"
"$OUT/altscreen_worker"

printf '%-32s ' altscreen_readiness_test
cc -std=gnu99 -O1 -Wall -Wextra -Werror \
    -Icommon tests/altscreen_readiness_test.c altscreen_render/frame_io.c \
    -lpthread -o "$OUT/altscreen_readiness"
"$OUT/altscreen_readiness"

# The parity half needs car frames and navigation-app art, which are never
# committed: CARD_REC_FIXTURES opts in, otherwise it SKIPs after the API checks.
printf '%-32s ' card_rec_test
cc -std=c99 -O1 -g -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined \
    -Ialtscreen_render tests/card_rec_test.c altscreen_render/card_rec.c \
    altscreen_render/card_rec_match.c altscreen_render/card_rec_load.c \
    altscreen_render/card_rec_gates.c altscreen_render/card_rec_text.c altscreen_render/card_rec_stab.c \
    -lz -o "$OUT/card_rec"
"$OUT/card_rec"

# The time-driven stabiliser feed; with CARD_REC_FIXTURES it also replays the
# reference decisions as sequences.
printf '%-32s ' card_rec_stab_test
cc -std=c99 -O1 -g -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined \
    -Ialtscreen_render tests/card_rec_stab_test.c altscreen_render/card_rec.c \
    altscreen_render/card_rec_match.c altscreen_render/card_rec_load.c \
    altscreen_render/card_rec_gates.c altscreen_render/card_rec_text.c altscreen_render/card_rec_stab.c \
    -o "$OUT/card_rec_stab"
"$OUT/card_rec_stab"

printf '%-32s ' altscreen_timing_test
cc -std=gnu99 -O1 -Wall -Wextra -Werror tests/altscreen_timing_test.c -o "$OUT/altscreen_timing"
"$OUT/altscreen_timing"

printf '%-32s ' gl_program_cache_test
cc -std=gnu99 -O1 -Wall -Wextra -Werror -Wno-unused-function \
    -Ialtscreen_render/hostcheck -Icommon tests/gl_program_cache_test.c -o "$OUT/gl_program_cache"
"$OUT/gl_program_cache"

if [ "$(uname)" = Darwin ]; then ALT_DEAD_STRIP=-Wl,-dead_strip; else ALT_DEAD_STRIP=-Wl,--gc-sections; fi
for suite in present first_frame; do
    printf '%-32s ' "altscreen_${suite}_test"
    cc -std=gnu99 -O1 -Wall -Wextra -Werror -Wno-unused-function \
        -ffunction-sections -fdata-sections -Ialtscreen_render/hostcheck -Icommon \
        -Itoolchain/qnx65-abi/include/OMX "tests/altscreen_${suite}_test.c" \
        "$ALT_DEAD_STRIP" -lpthread -lm -o "$OUT/altscreen_$suite"
    "$OUT/altscreen_$suite"
done

printf '%-32s ' maneuver_surface_test
cc -std=gnu99 -O1 -Wall -Wextra -Werror -Wno-unused-function \
    -ffunction-sections -fdata-sections -Imaneuver_render/hostcheck -Ialtscreen_render/hostcheck -Icommon \
    tests/maneuver_surface_test.c "$ALT_DEAD_STRIP" -lpthread -lm -o "$OUT/maneuver_surface"
"$OUT/maneuver_surface"

printf '%-32s ' maneuver_reroute_clear
bash scripts/test_maneuver_reroute.sh

printf '%-32s ' waze_card_maneuver_test
bash scripts/test_waze_card_maneuver.sh

printf '%-32s ' rgd_lane_cache_test
python3 -I tests/test_rgd_lane_cache.py

printf '%-32s ' rgd_tlv_test
cc -std=c99 -O1 -Wall -Wextra -Werror -Wno-unused-variable -Wno-unused-function \
    -DENABLE_LOGGING=0 -Ihook tests/rgd_tlv_test.c hook/routeguidance/rgd_tlv.c \
    -o "$OUT/rgd_tlv"
"$OUT/rgd_tlv"

printf '%-32s ' tel_hook_test
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O1 -Wall -Wextra -Werror -Wno-unused-function \
    -DENABLE_LOGGING=0 -Ihook tests/tel_hook_test.c hook/telephony/tel_hook.c \
    hook/framework/iap2_protocol.c -o "$OUT/tel_hook"
"$OUT/tel_hook"

printf '%-32s ' applinks_hook_test
cc -std=gnu99 -O2 -Wall -Wextra -Werror -Ihook \
    tests/applinks_hook_test.c hook/applinks/applinks_hook.c \
    hook/coverart/coverart_stream.c hook/framework/iap2_protocol.c -lpthread -o "$OUT/applinks"
"$OUT/applinks"

printf '%-32s ' vehicle_hook_test
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O1 -Wall -Wextra -Werror -Wno-unused-function \
    -DENABLE_LOGGING=0 -DVEHICLE_HOOK_TESTING -Ihook tests/vehicle_hook_test.c hook/vehicle/vehicle_hook.c \
    hook/framework/iap2_protocol.c -o "$OUT/vehicle_hook"
"$OUT/vehicle_hook"

printf '%-32s ' dest_hook_test
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O1 -g -Wall -Wextra -Werror -Wno-unused-function \
    -fsanitize=address,undefined -DENABLE_LOGGING=0 -DDEST_HOOK_TESTING \
    -Ihook tests/dest_hook_test.c hook/destination/dest_hook.c \
    hook/framework/iap2_protocol.c -lpthread -lm -o "$OUT/dest_hook"
"$OUT/dest_hook"

printf '%-32s ' media_nav_hook_test
cc -std=c99 -O1 -Wall -Wextra -Werror -Wno-unused-function \
    -DENABLE_LOGGING=0 -DMEDIA_NAV_HOOK_TESTING -Ihook tests/media_nav_hook_test.c hook/media/media_nav_hook.c \
    hook/framework/iap2_protocol.c -lpthread -o "$OUT/media_nav_hook"
"$OUT/media_nav_hook"

printf '%-32s ' decoder_optimize_hook_test
cc -std=gnu99 -O1 -Wall -Wextra -Werror -Wno-unused-function \
    -DENABLE_LOGGING=0 -DDECODER_OPTIMIZE_HOOK_TESTING -Ihook tests/decoder_optimize_hook_test.c hook/decoder_optimize/decoder_optimize_hook.c \
    -o "$OUT/decoder_optimize_hook"
"$OUT/decoder_optimize_hook"

# The same suite with the real logging.c, as in the shipping .so: the refusal
# branches' log arguments are evaluated for real here, so an unprobed
# dereference in a log line cannot hide behind ENABLE_LOGGING=0.
printf '%-32s ' decoder_optimize_hook_logging_test
cc -std=gnu99 -O1 -Wall -Wextra -Werror -Wno-unused-function \
    -DENABLE_LOGGING=1 -DDECODER_OPTIMIZE_HOOK_TESTING -Ihook tests/decoder_optimize_hook_test.c hook/decoder_optimize/decoder_optimize_hook.c \
    hook/framework/logging.c -lpthread -o "$OUT/decoder_optimize_hook_logging"
"$OUT/decoder_optimize_hook_logging"

printf '%-32s ' inject_generation_test
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O1 -Wall -Wextra -Werror -Wno-unused-function \
    -DENABLE_LOGGING=0 -Ihook -Ihook/framework tests/inject_generation_test.c -o "$OUT/inject_generation"
"$OUT/inject_generation"

printf '%-32s ' airplay_seams_teardown_test
cc -std=gnu99 -O1 -g -Wall -Wextra -Werror -Wno-unused-variable -Wno-unused-but-set-variable \
    -fsanitize=address,undefined -Ihook -Ihook/framework \
    tests/airplay_seams_teardown_test.c -lpthread -o "$OUT/airplay_seams_teardown"
"$OUT/airplay_seams_teardown"

printf '%-32s ' state_trace_test
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Ihook \
    -DENABLE_LOGGING=0 -DENABLE_STATE_TRACE=1 \
    tests/state_trace_test.c hook/framework/state_trace.c \
    hook/framework/iap2_protocol.c -o "$OUT/state_trace"
"$OUT/state_trace" && echo OK

printf '%-32s ' signal_guard_test
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -pedantic -Ihook \
    tests/signal_guard_test.c hook/framework/signal_guard.c \
    -o "$OUT/signal_guard"
"$OUT/signal_guard"

printf '%-32s ' bus_transport_test
cc -std=gnu99 -O2 -Wall -Wextra -Werror \
    -Wno-unused-variable -Wno-unused-but-set-variable -Ihook \
    tests/bus_transport_test.c hook/framework/signal_guard.c \
    -lpthread -o "$OUT/bus_transport"
"$OUT/bus_transport"

printf '%-32s ' state_trace_logger_test
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Ihook \
    -DENABLE_LOGGING=0 -DENABLE_STATE_TRACE=1 \
    tests/state_trace_logger_test.c hook/framework/logging.c \
    -lpthread -ldl -o "$OUT/state_trace_logger"
"$OUT/state_trace_logger" && echo OK

printf '%-32s ' alt_pace_logger_test
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Ihook \
    -DENABLE_LOGGING=0 -DENABLE_ALTSCREEN_PACE_TRACE=1 \
    tests/state_trace_logger_test.c hook/framework/logging.c \
    -lpthread -ldl -o "$OUT/alt_pace_logger"
"$OUT/alt_pace_logger" && echo OK

printf '%-32s ' state_trace_analyzer_test
trace_summary=$(python3 tools/analyze_carplay_state_trace.py \
    tests/fixtures/state_trace_sample.log)
printf '%s\n' "$trace_summary" | grep -q \
    'buffered_pre_rate_qsa_writes: 0'
printf '%s\n' "$trace_summary" | grep -q \
    'compressed_queue_failures: 0'
printf '%s\n' "$trace_summary" | grep -q \
    'flush_applied_events: 0'
printf '%s\n' "$trace_summary" | grep -q \
    'pid 4242 generation 0: Pre-Identify process events only'
printf '%s\n' "$trace_summary" | grep -q \
    'pid 4242 generation 1: The traced transport/render path and stock media-route declaration completed through QSA.'
printf '%s\n' "$trace_summary" | grep -q \
    'pid 4242 generation 2: No outbound 0x5000 was constructed'
printf '%s\n' "$trace_summary" | grep -q \
    'pid 4343 generation 1: No outbound 0x5000 was constructed'
printf '%s\n' "$trace_summary" | grep -q \
    'pid 4242 generation 3: Stock type 100 released the stock Media route while type 103 kept rendering'
printf '%s\n' "$trace_summary" | grep -q \
    'pid 4242 generation 4: The traced transport/render path and stock media-route declaration completed through QSA.'
printf '%s\n' "$trace_summary" | grep -q \
    'route_reacquire_missing: 1'
printf '%s\n' "$trace_summary" | grep -q \
    'hid_report_posts: 1'
printf '%s\n' "$trace_summary" | grep -q \
    "now_playing_retry_actions: \['queued'\]"
printf '%s\n' "$trace_summary" | grep -q \
    "'upmix': 'scene'"
printf '%s\n' "$trace_summary" | grep -q \
    "qsa_open_actions: \['cold_buffered'\]"
printf '%s\n' "$trace_summary" | grep -q \
    "audio_route_actions: \['request'\]"
printf '%s\n' "$trace_summary" | grep -q \
    'qsa_cold_bootstrap_failures: 0'
printf '%s\n' "$trace_summary" | grep -q \
    'buffered_packet_anomalies:'
printf '%s\n' "$trace_summary" | grep -q \
    "'zero-pcm': 1"
printf '%s\n' "$trace_summary" | grep -q \
    'buffered_sequence_gaps: 1'
printf '%s\n' "$trace_summary" | grep -q \
    'apap_max_gap_ms: 141'
printf '%s\n' "$trace_summary" | grep -q \
    'qsa_ring_wait_max_ms: 143'
printf '%s\n' "$trace_summary" | grep -q \
    'qsa_cadence_max_gap_ms: 146'
printf '%s\n' "$trace_summary" | grep -q \
    'qsa_device_underruns: 1'
printf '%s\n' "$trace_summary" | grep -q \
    'audio_health_decision: QSA device underrun counter advanced'
printf '%s\n' "$trace_summary" | grep -q \
    'flush_restart_sequence_gaps: 1'
printf '%s\n' "$trace_summary" | grep -q \
    'flush_restart_anchors: 2'
printf '%s\n' "$trace_summary" | grep -q \
    'flush_boundaries_crossed: 1'
printf '%s\n' "$trace_summary" | grep -q \
    'flush_discarded_packets_total: 497'
printf '%s\n' "$trace_summary" | grep -q \
    'flush_restart_apap_gaps: 1'
printf '%s\n' "$trace_summary" | grep -q \
    'flush_restart_qsa_gaps: 1'
printf '%s\n' "$trace_summary" | grep -q \
    'flush_restart_qsa_write_anomalies: 1'
printf '%s\n' "$trace_summary" | grep -q \
    'qsa_queue_prefill_clock_resets: 1'
printf '%s\n' "$trace_summary" | grep -q \
    'qsa_buffered_silence_periods: 1'
printf '%s\n' "$trace_summary" | grep -q \
    'flush_restart_buffered_silences: 1'
printf '%s\n' "$trace_summary" | grep -q \
    'steady_buffered_silences: 0'
printf '%s\n' "$trace_summary" | grep -q \
    'steady_qsa_gaps: 0'
printf '%s\n' "$trace_summary" | grep -q \
    'audio_health_decision: All recorded buffered/QSA anomalies followed FLUSHBUFFERED within 2000 ms'
lifecycle_summary=$(python3 tools/analyze_carplay_state_trace.py \
    tests/fixtures/state_trace_lifecycle_sample.log)
printf '%s\n' "$lifecycle_summary" | grep -q \
    'buffered_initial_rates: \[0\]'
printf '%s\n' "$lifecycle_summary" | grep -q \
    'buffered_pre_rate_qsa_writes: 1'
printf '%s\n' "$lifecycle_summary" | grep -q \
    'compressed_queue_max_packets: 10'
printf '%s\n' "$lifecycle_summary" | grep -q \
    'compressed_queue_max_bytes: 400'
printf '%s\n' "$lifecycle_summary" | grep -q \
    'compressed_queue_backpressure_events: 1'
printf '%s\n' "$lifecycle_summary" | grep -q \
    'compressed_queue_failures: 1'
printf '%s\n' "$lifecycle_summary" | grep -q \
    'flush_applied_events: 1'
printf '%s\n' "$lifecycle_summary" | grep -q \
    'flush_removed_compressed_packets: 2'
printf '%s\n' "$lifecycle_summary" | grep -q \
    'flush_removed_pcm_frames: 1024'
echo OK

printf '%-32s ' apac_integration_test
c++ -std=c++11 -O2 -w -fno-exceptions -fno-rtti \
    -Iapac_decoder/include -Ihook -Ihook/audio -x c++ \
    tests/apac_integration_test.c hook/audio/apap_crypto.c \
    hook/audio/spatial_downmix.c hook/audio/apac_bridge.cpp \
    apac_decoder/src/*.cpp -o "$OUT/integration"
"$OUT/integration"


printf '%-32s ' upmix_lang_test
out=$(python3 -I tests/upmix_lang_test.py) || { echo "$out"; exit 1; }
printf '%s\n' "$out" | tail -1

printf '%-32s ' install_dio_test
sh scripts/test_install_dio.sh

printf '%-32s ' install_listing_test
sh scripts/test_install_listing.sh

printf '%-32s ' install_ncm_test
sh scripts/test_install_ncm.sh

printf '%-32s ' install_java_gate_test
sh scripts/test_install_java_gate.sh

printf '%-32s ' java_variants_link_test
bash scripts/build_java.sh > /dev/null
bash scripts/audit_java_variants.sh

printf '%-32s ' binpatch_test
bash scripts/test_binpatch.sh
printf '%-32s ' stock_guard_test
python3 tests/test_stock_guard.py
printf '%-32s ' airplay_profile_test
python3 -m unittest discover -s tests -p test_airplay_profile.py
printf '%-32s ' airplay_layout_test
bash scripts/test_airplay_layout.sh
printf '%-32s ' network_patcher_test
python3 -m unittest discover -s tests -p test_network_patcher.py
printf '%-32s ' install_e2e_test
bash scripts/test_install_e2e.sh
printf '%-32s ' install_network_policy_test
bash scripts/test_install_network_policy.sh

printf '%-32s ' logging_mib_test
sh scripts/test_logging_mib.sh

printf '%-32s ' supervisor_lifecycle_test
sh scripts/test_supervisor_lifecycle.sh
