#!/bin/sh
# Firmware gates of the M.I.B. installer:
#  - java_jar(): E2P region US/ER/JP -> carplay_hook.jar, CN -> carplay_hook_cn.jar, else none;
#  - train_verified(): only the trains this release was verified on; the whole installer
#    refuses any other train on every run and leaves the unit untouched;
#  - read_train()/train_field(): the E2P train (modifyE2P r 3A0 19, bytes spaced or not)
#    decodes to text and splits into platform/region/brand/version;
#  - read_amp(): the amplifier coding byte (modifyE2P r FC 1) -> external / internal / unknown;
#  - read_usb_coding()/check_usb_coding(): 5F byte 19 (modifyE2P r 104 1, bits 6-7) -> ipod / usb_full / charging_only / off / unknown.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SRC=$ROOT/install_MoreIncredibleBash/mod/custom.sh
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
{ echo 'set -u'
  echo 'STOCK_TMP=/tmp'
  sed -n '/^java_jar()/,/^}/p;/^train_verified()/,/^}/p;/^e2p_bytes()/,/^}/p;/^E2P_READ=/p;/^read_train()/,/^}/p;/^train_field()/,/^}/p;/^E2P_AMP_READ=/p;/^read_amp()/,/^}/p;/^E2P_USB_READ=/p;/^read_usb_coding()/,/^}/p;/^check_usb_coding()/,/^}/p;/^E2P_CAR_READ=/p;/^read_car_name()/,/^}/p;/^gate_audio()/,/^}/p' "$SRC" "$ROOT/deploy/binpatch/stock_guard.sh"
} > "$T/f.sh"
fail() { echo "FAIL ($1): $2"; exit 1; }
shells=
for s in /bin/ksh /bin/mksh "$(command -v mksh 2>/dev/null)" /bin/sh; do [ -x "$s" ] && shells="$shells $s"; done
for sh in $shells; do
    # Truncated names and KR strings below are synthetic negative-test inputs,
    # not an inventory of real firmware releases.
    for case in MHI2Q_US_AUG22_P508:carplay_hook.jar MHI2Q_ER_AUG22_P509:carplay_hook.jar MHI2Q_JP_AUG22_P101:carplay_hook.jar \
                MHI2Q_CN_AUG22_K100:carplay_hook_cn.jar MHI2Q_CN_AUG22_P1002:carplay_hook_cn.jar MHI2Q_CN_AUG22_P1301:carplay_hook_cn.jar MHI2Q_CN_AUG22_P1404:carplay_hook_cn.jar MHI2Q_KR_AUG22_P500: :; do
        train=${case%%:*}; want=${case#*:}
        got=$("$sh" -c ". $T/f.sh; TRAIN=$train; java_jar")
        [ "$got" = "$want" ] || fail "$sh" "train '$train' -> '$got', want '$want'"
    done
    for case in MHI2Q_US_AUG22_P5087:y MHI2Q_ER_AUG22_P5092:y MHI2Q_ER_AUG22_P5152:y MHI2Q_JP_AUG22_P1017:y MHI2Q_CN_AUG22_K1004:y MHI2Q_CN_AUG22_P1002:y MHI2Q_CN_AUG22_P1301:y MHI2Q_CN_AUG22_P1404:y \
                MHI2Q_US_AUG22_P4246:n MHI2Q_US_AUG22_P4171:n MHI2Q_ER_AUG22_P4170:n MHI2Q_US_AUG22_P508:n \
                MHI2Q_ER_AUG22_P50921:n MHI2Q_CN_AUG22_P100:n MHI2Q_CN_AUG22_P10020:n MHI2Q_CN_AUG22_P130:n MHI2Q_CN_AUG22_P13010:n MHI2Q_CN_AUG22_P140:n MHI2Q_CN_AUG22_P14040:n MHI2Q_KR_AUG22_P5000:n :n; do
        train=${case%:*}; want=${case##*:}
        got=$("$sh" -c ". $T/f.sh; TRAIN=$train; train_verified && echo y || echo n")
        [ "$got" = "$want" ] || fail "$sh" "train_verified '$train' -> '$got', want '$want'"
    done


    # The real installer, up to the firmware gate, on a unit tree under $T/u: P4246 (issue #50),
    # P4212 (issue #64) and an unknown region are refused three times in a row, nothing written.
    rm -rf "$T/u" "$T/mod"
    mkdir -p "$T/u/mnt/app/eso/hmi/lsd/jars" "$T/u/mnt/system" "$T/u/tmp" "$T/mod/carplay/root"
    echo stock > "$T/u/mnt/app/eso/hmi/lsd/jars/stock.jar"
    echo payload > "$T/mod/carplay/root/file"; echo ./file > "$T/mod/carplay/manifest.txt"
    cp "$ROOT/wireless/integration/installer_wifi.sh" "$ROOT/deploy/binpatch/stock_guard.sh" "$T/mod/carplay/"
    sed -e "s#/mnt/#$T/u/mnt/#g" -e "s#/tmp/#$T/u/tmp/#g" "$SRC" > "$T/mod/custom.sh"
    cp -R "$T/u" "$T/u.before"
    for train in MHI2Q_US_AUG22_P4246 MHI2Q_ER_AUG22_P4212 MHI2Q_KR_AUG22_P5000; do
        printf '0x3a0 %s\n' "$(printf '%s' "$train" | od -An -tx1 | tr -d '\n')" > "$T/refused"
        for attempt in 1 2 3; do
            rc=0; E2P_READ="cat $T/refused" "$sh" "$T/mod/custom.sh" install > "$T/log" 2>&1 || rc=$?
            [ "$rc" = 1 ] && grep -q "FAILED: FIRMWARE $train" "$T/log" || fail "$sh" "$train run $attempt not refused (rc=$rc)"
            diff -r "$T/u.before" "$T/u" > /dev/null || fail "$sh" "$train run $attempt changed the unit"
        done
    done
    rm -rf "$T/u.before"

    # modifyE2P output: address, then the bytes, spaced (1-2 lines) or run together
    printf '0x000003a0 4d 48 49 32 51 5f 43 4e 5f 41 55 47 32\n0x000003ad 32 5f 4b 31 30 30 34\n' > "$T/cn"
    printf '0x3a0: 4d484932515f434e5f41554732325f5031303032\n' > "$T/cn1002"
    printf '0x3a0: 4d484932515f434e5f41554732325f5031333031\n' > "$T/cn1301"
    printf '0x3a0: 4d484932515f434e5f41554732325f5031343034\n' > "$T/cn1404"
    printf '0x3a0: 4D484932515F55535F41554732325F5035303837\n' > "$T/us"
    printf 'E2P read\n0x000003a0 4d 48 49 32 5f 45 52 5f 56 57 47 31 33 5f 50 34 35 32 31\n' > "$T/vw"
    printf '0x000003a0 4d 48 49 32 51 5f 45 52 5f 50 4f 47 32 34 5f 50 35 30 30 30\n' > "$T/po"
    # the train padded with spaces, with 0xFF, or ended by NUL with junk behind it
    printf '0x3a0 \t4d 48 49 32 51 5f 55 53 5f 41 55 47 32 32 5f 50\n0x3b0 \t35 30 38 37 20 20 20 20 20\n' > "$T/sp"
    printf '0x3a0 \t4d 48 49 32 51 5f 55 53 5f 41 55 47 32 32 5f 50\n0x3b0 \t35 30 38 37 ff ff ff ff ff\n' > "$T/ff"
    printf '0x3a0 \t4d 48 49 32 51 5f 45 52 5f 41 55 47 32 32 5f 50\n0x3b0 \t35 30 39 32 00 41 42 20 31\n' > "$T/nul"
    for case in "cn:MHI2Q_CN_AUG22_K1004:MHI2Q:CN:AUG22:K1004" "cn1002:MHI2Q_CN_AUG22_P1002:MHI2Q:CN:AUG22:P1002" "cn1301:MHI2Q_CN_AUG22_P1301:MHI2Q:CN:AUG22:P1301" "cn1404:MHI2Q_CN_AUG22_P1404:MHI2Q:CN:AUG22:P1404" "us:MHI2Q_US_AUG22_P5087:MHI2Q:US:AUG22:P5087" \
                "vw:MHI2_ER_VWG13_P4521:MHI2:ER:VWG13:P4521" "po:MHI2Q_ER_POG24_P5000:MHI2Q:ER:POG24:P5000" \
                "sp:MHI2Q_US_AUG22_P5087:MHI2Q:US:AUG22:P5087" "ff:MHI2Q_US_AUG22_P5087:MHI2Q:US:AUG22:P5087" \
                "nul:MHI2Q_ER_AUG22_P5092:MHI2Q:ER:AUG22:P5092"; do
        f=${case%%:*}; want=${case#*:}
        got=$(E2P_READ="cat $T/$f" "$sh" -c ". $T/f.sh; read_train; echo \$TRAIN:\$(train_field 1):\$(train_field 2):\$(train_field 3):\$(train_field 4)")
        [ "$got" = "$want" ] || fail "$sh" "E2P $f -> '$got', want '$want'"
    done
    got=$(E2P_READ="cat $T/sp" "$sh" -c ". $T/f.sh; read_train; train_verified && echo y || echo n")
    [ "$got" = y ] || fail "$sh" "space-padded P5087 not verified"
    got=$(E2P_READ="false" "$sh" -c ". $T/f.sh; read_train; echo \"[\$TRAIN]\"")
    [ "$got" = "[]" ] || fail "$sh" "unreadable E2P -> '$got'"
    for case in "0x000000fc 02:external" "0xfc: 01:internal" "0x000000fc ff:unknown" ":unknown"; do
        line=${case%:*}; want=${case##*:}
        got=$(E2P_AMP_READ="echo $line" "$sh" -c ". $T/f.sh; read_amp; echo \$AMP")
        [ "$got" = "$want" ] || fail "$sh" "amp '$line' -> '$got', want '$want'"
    done
    for case in "0x00000104 e4:ipod" "0x104: C0:ipod" "0x104: ff:ipod" \
                "0x00000104 a4:usb_full" "0x104: 80:usb_full" "0x104: BF:usb_full" \
                "0x00000104 44:charging_only" "0x104: 7f:charging_only" \
                "0x00000104 04:off" "0x104: 3f:off" \
                "0x00000104 zz:unknown" "0x104: failed:unknown" "0x104: bad read:unknown" \
                "0x000000fc 02:unknown" "0x0001104 e4:unknown" "0x104 e4 00:unknown" ":unknown"; do
        line=${case%:*}; want=${case##*:}
        got=$(E2P_USB_READ="echo $line" "$sh" -c ". $T/f.sh; read_usb_coding; echo \$USB_CODING")
        [ "$got" = "$want" ] || fail "$sh" "usb_coding '$line' -> '$got', want '$want'"
    done
    # Non-zero reader exit must be rejected as unknown even if stdout contains a valid 0x104 byte
    cat > "$T/usb_fail_rc.sh" <<'EOF'
#!/bin/sh
echo "0x00000104 e4"
exit 1
EOF
    chmod 755 "$T/usb_fail_rc.sh"
    got=$(E2P_USB_READ="$T/usb_fail_rc.sh" "$sh" -c ". $T/f.sh; read_usb_coding; echo \$USB_CODING")
    [ "$got" = "unknown" ] || fail "$sh" "usb_fail_rc -> '$got', want 'unknown'"
    # Realistic multi-line modifyE2P stdout (DSI header line + tabbed hex byte)
    printf 'Wait for DSI to connect...\n0x104 \ta4 \n' > "$T/usb_multiline"
    got=$(E2P_USB_READ="cat $T/usb_multiline" "$sh" -c ". $T/f.sh; read_usb_coding; echo \$USB_CODING:\$USB_CODING_HEX")
    [ "$got" = "usb_full:a4" ] || fail "$sh" "usb_multiline -> '$got', want 'usb_full:a4'"
    for case in "a4:usb_full" "44:charging_only" "04:off"; do
        hx=${case%%:*}; want=${case#*:}
        got=$(E2P_USB_READ="echo 0x00000104 $hx" "$sh" -c ". $T/f.sh; check_usb_coding")
        case $got in *"WARN: 5F coding byte 19"*"USB=$want"*"carplay_activation"*) ;; *) fail "$sh" "missing $want warning: $got" ;; esac
    done
    got=$(E2P_USB_READ="echo 0x00000104 e4" "$sh" -c ". $T/f.sh; check_usb_coding")
    case $got in *WARN*) fail "$sh" "unexpected warning for ipod: $got" ;; *"iPod (USB bits OK"*) ;; *) fail "$sh" "missing ipod message: $got" ;; esac
    got=$(E2P_USB_READ="false" "$sh" -c ". $T/f.sh; check_usb_coding")
    case $got in *WARN*) fail "$sh" "unreadable usb coding must not print WARN: $got" ;; *"unreadable"*) ;; *) fail "$sh" "missing unreadable status: $got" ;; esac
    # 5F car model decoding from E2P 0xF1..0xF3 (#237)
    for case in \
        "0x000000f1 01 94 53=Audi S5" \
        "0xf1: 019453=Audi S5" \
        "0x000000f1 01 94 63=Audi RS5" \
        "0x000000f1 01 94 03=Audi A5" \
        "0x000000f1 01 94 01=Audi A4" \
        "0x000000f1 01 94 52=Audi S4" \
        "0x000000f1 01 94 62=Audi RS4" \
        "0x000000f1 01 24 06=Audi Q5" \
        "0x000000f1 01 24 56=Audi SQ5" \
        "0x000000f1 01 37 06=Audi Q7" \
        "0x000000f1 01 37 56=Audi SQ7" \
        "0x000000f1 01 72 06=Audi Q2" \
        "0x000000f1 01 73 03=Audi A3" \
        "0x000000f1 01 73 63=Audi RS3" \
        "0x000000f1 01 33 04=Audi TT" \
        "0x000000f1 01 33 55=Audi TTS" \
        "0x000000f1 01 33 64=Audi TT RS" \
        "0x000000f1 01 27 04=Audi R8" \
        "0x000000f1 02 94 53=Audi" \
        "0x000000f1 01 94=Audi" \
        "0x000000f1 01 94 53 00=Audi" \
        "0x000000f1 zz 94 53=Audi" \
        "0x000000f2 01 94 53=Audi" \
        "=Audi"; do
        line=${case%%=*}; want=${case#*=}
        got=$(E2P_CAR_READ="echo $line" "$sh" -c ". $T/f.sh; read_car_name; echo \"\$CAR_NAME\"")
        [ "$got" = "$want" ] || fail "$sh" "car_name '$line' -> '$got', want '$want'"
    done
    # gate_audio writes CP_VEHICLE_DISPLAY_NAME default and honors explicit runtime override
    cp "$ROOT/deploy/smartphone_integrator/carplay.env" "$T/carplay_car.env"
    ENV_FILE="$T/carplay_car.env" E2P_AMP_READ="echo 0xfc 02" E2P_CAR_READ="echo 0x000000f1 01 94 53" \
        DEVA_PATCHED=1 DEVA_CHANNELS=6 "$sh" -c ". $T/f.sh; gate_audio" > "$T/car-log"
    got=$("$sh" -c "unset CP_VEHICLE_DISPLAY_NAME; . $T/carplay_car.env; echo \"\$CP_VEHICLE_DISPLAY_NAME\"")
    [ "$got" = "Audi S5" ] || fail "$sh" "carplay.env CP_VEHICLE_DISPLAY_NAME='$got', want 'Audi S5'"
    got=$("$sh" -c "export CP_VEHICLE_DISPLAY_NAME='Custom S5'; . $T/carplay_car.env; echo \"\$CP_VEHICLE_DISPLAY_NAME\"")
    [ "$got" = "Custom S5" ] || fail "$sh" "carplay.env override CP_VEHICLE_DISPLAY_NAME='$got', want 'Custom S5'"
    printf 'My Custom Audi\r\n' > "$T/vehicle_name"
    got=$("$sh" -c "unset CP_VEHICLE_DISPLAY_NAME; CP_VEHICLE_NAME_FILE='$T/vehicle_name' . $T/carplay_car.env; echo \"\$CP_VEHICLE_DISPLAY_NAME\"")
    [ "$got" = "My Custom Audi" ] || fail "$sh" "vehicle_name file override='$got', want 'My Custom Audi'"
    # Execute the real carplay.env after gate_audio: single AUDIO_AMP_MODE hardware
    # profile derives AUDIO_DEVA_PATCHED, AUDIO_EXTERNAL_AMP, AUDIO_SPATIAL,
    # AUDIO_SPATIAL_ATMOS, and AUDIO_UPMIX_PROFILE cleanly without modifying carplay_startup.sh.
    for coding in 01 02 ff missing; do
        cp "$ROOT/deploy/smartphone_integrator/carplay.env" "$T/carplay.env"
        reader="echo 0xfc $coding"
        [ "$coding" != missing ] || reader=false
        ENV_FILE="$T/carplay.env" E2P_AMP_READ="$reader" DEVA_PATCHED=1 DEVA_CHANNELS=6 "$sh" -c ". $T/f.sh; gate_audio" > "$T/amp-log"
        "$sh" -c ". $T/carplay.env; env" > "$T/amp-env"
        expected=0; want_mode=internal
        [ "$coding" != 02 ] || { expected=1; want_mode=external; }
        grep -qx "export AUDIO_AMP_MODE=$want_mode" "$T/carplay.env" || fail amp-policy "$coding wrong AUDIO_AMP_MODE (want $want_mode)"
        grep -qx "AUDIO_DEVA_PATCHED=1" "$T/amp-env" || fail deva-policy "$coding patched driver not exported"
        grep -qx "AUDIO_EXTERNAL_AMP=$expected" "$T/amp-env" || fail amp-policy "$coding not applied in carplay.env"
        grep -qx "AUDIO_SPATIAL=$expected" "$T/amp-env" || fail amp-policy "$coding wrong spatial policy"
        grep -qx "AUDIO_SPATIAL_ATMOS=0" "$T/amp-env" || fail amp-policy "$coding wrong Atmos policy on 6ch"
        grep -qx "AUDIO_UPMIX_PROFILE=stock_51" "$T/amp-env" || fail amp-policy "$coding wrong UpMix profile on 6ch"
        cp "$T/carplay.env" "$T/carplay.env.once"
        ENV_FILE="$T/carplay.env" E2P_AMP_READ="$reader" DEVA_PATCHED=1 DEVA_CHANNELS=6 "$sh" -c ". $T/f.sh; gate_audio" > "$T/amp-log"
        cmp -s "$T/carplay.env" "$T/carplay.env.once" || fail amp-policy "$coding reinstall not idempotent"
        # A driver that stayed stock -> AUDIO_AMP_MODE=stock (no upgrades, no DSP/5.1).
        ENV_FILE="$T/carplay.env" E2P_AMP_READ="$reader" DEVA_PATCHED=0 "$sh" -c ". $T/f.sh; gate_audio" > "$T/amp-log"
        "$sh" -c ". $T/carplay.env; env" > "$T/amp-env"
        grep -qx "export AUDIO_AMP_MODE=stock" "$T/carplay.env" &&
            grep -qx "AUDIO_DEVA_PATCHED=0" "$T/amp-env" &&
            grep -qx "AUDIO_EXTERNAL_AMP=0" "$T/amp-env" && grep -qx "AUDIO_SPATIAL=0" "$T/amp-env" ||
            fail deva-policy "$coding stock driver kept an upgraded path"
    done
    # Verify external_512 profile derivation directly in carplay.env.
    sed 's/^export AUDIO_AMP_MODE=.*/export AUDIO_AMP_MODE=external_512/' "$ROOT/deploy/smartphone_integrator/carplay.env" > "$T/carplay512.env"
    "$sh" -c ". $T/carplay512.env; env" > "$T/amp512-env"
    grep -qx "AUDIO_DEVA_PATCHED=1" "$T/amp512-env" && grep -qx "AUDIO_EXTERNAL_AMP=1" "$T/amp512-env" &&
        grep -qx "AUDIO_SPATIAL=1" "$T/amp512-env" && grep -qx "AUDIO_SPATIAL_ATMOS=1" "$T/amp512-env" &&
        grep -qx "AUDIO_SPATIAL_ATMOS_MODE=passthrough" "$T/amp512-env" && grep -qx "AUDIO_UPMIX_PROFILE=clear_512" "$T/amp512-env" ||
        fail amp512-policy "external_512 did not derive full 5.1.2 Atmos + clear_512 policy"
done
echo "Firmware gates (Java variant by E2P region, verified trains, E2P train parse, amplifier coding):$shells PASS"
