#!/bin/sh
# patch_dio() from the M.I.B. installer on a trimmed stock-shaped dio_manager.json:
# adds every missing hook message ID (stock ones too, never twice), ORs the PASCD nmea bit,
# keeps "##" comment lines, backs up the original once, is a no-op on re-run, repairs a file that
# lost its nmea line to an older installer, and leaves an unexpected layout untouched.
# Runs under every POSIX/ksh shell available here (QNX 6.5 /bin/sh is pdksh).
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SRC=$ROOT/install_MoreIncredibleBash/mod/custom.sh
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT

{ echo 'set -u'
  sed -n '/^SWITCH=$/p;/^MADE=/p;/^activate()/,/^}/p;/^made()/p;/^current()/,/^}/p' "$SRC"
  sed -n '/^backup_once()/,/^}/p' "$SRC"
  sed -n '/^DIO_SENT_IDS=/p;/^DIO_RECV_IDS=/p' "$SRC"
  sed -n '/^add_ids()/,/^}/p;/^del_ids()/,/^}/p;/^add_nmea_speed()/,/^}/p;/^patch_dio()/,/^}/p' "$SRC"
  echo 'DIO=$1; patch_dio'
} > "$T/h.sh"
{ echo 'set -u'; sed -n '/^add_nmea_speed()/,/^}/p' "$SRC"
  echo 'for v in $1; do add_nmea_speed "    \"nmea\":\"$v\", x"; done'
} > "$T/n.sh"
# every last digit, then values that must stay as they are
NMEA_IN='0x0000 0x0001 0x0002 0x0003 0x0004 0x0005 0x0006 0x0007 0x0008 0x0009 0x000A 0x000B 0x000C 0x000D 0x000E 0x000F 0x000a 0x000b 0x000c 0x000d 0x000e 0x000f 0x3 0x01F3 0x 0x00G3 3'
NMEA_OUT='0x0008 0x0009 0x000A 0x000B 0x000C 0x000D 0x000E 0x000F 0x0008 0x0009 0x000A 0x000B 0x000C 0x000D 0x000E 0x000F 0x000a 0x000b 0x000c 0x000d 0x000e 0x000f 0xB 0x01FB 0x 0x00G3 3'
for v in $NMEA_OUT; do echo "    \"nmea\":\"$v\", x"; done > "$T/nmea"

cat > "$T/stock" <<'EOF'
        "nmea":"0x0003",
        ## 0x5000/* StartNowPlayingUpdates */
        "MessagesSentByAccessory":["0x5000", "0x5002", "0x4C05"],
        ## 0x5001/* NowPlayingUpdate */
        "MessagesReceivedFromDevice":["0x4E09", "0x5001", "0x4C04"],
EOF
cat > "$T/want" <<'EOF'
        "nmea":"0x000B",
        ## 0x5000/* StartNowPlayingUpdates */
        "MessagesSentByAccessory":["0x5000", "0x5002", "0x4C05", "0xAE00", "0xAE02", "0xFFFB", "0x4154", "0x4157", "0x415B", "0x415C", "0x415D", "0x415F", "0x4160", "0x4170", "0x5200", "0x5203", "0xA101", "0xAD00", "0xAD02", "0xAD03", "0x10DA", "0x10DC", "0x10DD"],
        ## 0x5001/* NowPlayingUpdate */
        "MessagesReceivedFromDevice":["0x4E09", "0x5001", "0x4C04", "0xAE01", "0xFFFA", "0xFFFC", "0x4155", "0x4158", "0x4171", "0x5201", "0x5202", "0x5204", "0xA100", "0xA102", "0xAD01", "0xAD04", "0x10DB"],
EOF

fail() { echo "FAIL ($1): $2"; exit 1; }
shells=
for s in /usr/bin/pdksh "$(command -v pdksh 2>/dev/null)" /bin/ksh /bin/mksh "$(command -v mksh 2>/dev/null)" /bin/dash /bin/sh; do
    [ -x "$s" ] && case " $shells " in *" $s "*) ;; *) shells="$shells $s" ;; esac
done
for sh in $shells; do
    cp "$T/stock" "$T/d"; rm -f "$T/d.carplay-stock"
    "$sh" "$T/h.sh" "$T/d" > /dev/null || fail "$sh" "patch returned non-zero"
    cmp -s "$T/d" "$T/want" || fail "$sh" "wrong result: $(diff "$T/want" "$T/d" | head -3)"
    cmp -s "$T/d.carplay-stock" "$T/stock" || fail "$sh" "backup is not the stock file"
    out=$("$sh" "$T/h.sh" "$T/d") || fail "$sh" "re-run returned non-zero"
    case $out in *'already registered'*) ;; *) fail "$sh" "re-run was not a no-op: $out" ;; esac
    cmp -s "$T/d" "$T/want" || fail "$sh" "re-run changed the file"

    "$sh" "$T/n.sh" "$NMEA_IN" > "$T/n" || fail "$sh" "nmea: non-zero"
    cmp -s "$T/n" "$T/nmea" || fail "$sh" "wrong nmea value: $(diff "$T/nmea" "$T/n" | head -3)"

    # The unit's shell rejects $((0x...)): older installers left an empty line in place of nmea there.
    sed 's/.*"nmea".*//' "$T/want" > "$T/d"
    "$sh" "$T/h.sh" "$T/d" > /dev/null || fail "$sh" "lost nmea line: patch returned non-zero"
    cmp -s "$T/d" "$T/want" || fail "$sh" "lost nmea line not repaired: $(diff "$T/want" "$T/d" | head -3)"

    # Without a stock backup, a missing nmea line must warn rather than silently claim +PASCD.
    sed 's/.*"nmea".*//' "$T/stock" > "$T/nonmea"; rm -f "$T/nonmea.carplay-stock"
    out=$("$sh" "$T/h.sh" "$T/nonmea") || fail "$sh" "missing nmea: patch returned non-zero"
    case $out in *'WARN dio_manager.json: nmea PASCD bit not set'*) ;; *) fail "$sh" "missing nmea did not warn: $out" ;; esac
    case $out in *'+PASCD'*) fail "$sh" "missing nmea still claimed +PASCD: $out" ;; esac

    # A sent ID in the received list (issue #23) and a received one in the sent list are moved.
    sed -e 's/"0x4C05"]/"0x4C05", "0x5201"]/' -e 's/\["0x4E09"/["0x5203", "0x4E09"/' "$T/stock" > "$T/d"
    "$sh" "$T/h.sh" "$T/d" > /dev/null || fail "$sh" "misplaced IDs: patch returned non-zero"
    cmp -s "$T/d" "$T/want" || fail "$sh" "misplaced IDs not moved: $(diff "$T/want" "$T/d" | head -3)"

    { cat "$T/stock"; grep MessagesSentByAccessory "$T/stock"; } > "$T/bad"; cp "$T/bad" "$T/bad0"
    "$sh" "$T/h.sh" "$T/bad" > /dev/null && fail "$sh" "duplicate list accepted"
    cmp -s "$T/bad" "$T/bad0" || fail "$sh" "unexpected layout was modified"
    [ ! -e "$T/bad.carplay-stock" ] || fail "$sh" "backup made for an untouched file"
done
ls "$T" | grep -q carplay-new && fail all "temporary file left behind"
echo "dio_manager.json every hook message ID (stock ones re-added when missing), nmea PASCD bit:$shells PASS"
