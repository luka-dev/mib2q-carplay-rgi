#!/bin/sh
# M.I.B. -> Advanced Settings -> Run Custom Script: save every CarPlay log to the SD card.
# QNX 6.5 /bin/sh is ksh (pdksh) - this script stays inside its portable subset.
#
# Each run writes <card>/carplay_logs/NNN/ (001, 002, ... - numbered, because the unit's
# clock is often wrong; info.txt records what the clock said) and then creates
# /tmp/carplay_verbose, which turns on the full hook and renderer diagnostics.
#
#   1. run it once        -> saves what is there now, switches verbose on
#   2. reconnect the phone and use CarPlay (the hook reads the marker per session)
#   3. run it again       -> saves the verbose session into the next folder
#
# The marker lives in RAM and is gone after a reboot.  Nothing is deleted on the unit.
#
# NNN/ is meant to be attached to a public issue, so it is cleaned at the end: phones, Wi-Fi
# names, addresses, serial numbers, coordinates and destinations become placeholders such as
# <mac-1>, the same value always getting the same one.  What a script cannot clean (crash
# dumps, archives, property lists) goes to NNN-private/, with the list of placeholders.
#
# The installer also puts this script on the unit as hooks/carplay_report.sh. "Save a bug report"
# in the CarPlay menu runs it there as `carplay_report.sh report`: same folders, on the first
# card that can take them, without going through the Green Engineering Menu.
# Copyright (c) 2026 LuKa (@LuKa_dev)
set -u
PATH=/proc/boot:/bin:/usr/bin:/usr/sbin:/sbin:/mnt/app/armle/bin:/mnt/app/armle/usr/bin:/mnt/app/armle/sbin:/mnt/app/armle/usr/sbin
export PATH
unset LD_PRELOAD

case $0 in */*) D=${0%/*} ;; *) D=. ;; esac
D=$(cd "$D" && pwd) || exit 1

# The logs live in the MMX's /tmp.  Forward a manual RCC launch.
if [ ! -d /mnt/app/eso/hmi/lsd ] && [ -d /net/mmx/mnt/app/eso/hmi/lsd ]; then
    exec on -f mmx /bin/sh "$D/custom.sh" ${1+"$@"}
fi

REPORT=
if [ "${1:-}" = report ]; then
    REPORT=1
    # CarPlay may be playing: a full sloginfo at normal priority disturbs the audio.
    if [ -z "${CP_REPORT_LOW:-}" ] && command -v on >/dev/null 2>&1; then
        CP_REPORT_LOW=1; export CP_REPORT_LOW
        exec on -p 5 /bin/sh "$D/${0##*/}" report
    fi
fi

SRC=${CP_LOG_SRC:-/tmp}                  # override only for a host test
CARD=${D%/mod}                           # this script sits in <card>/mod/

# The card may be mounted read-only: remount the mount point that holds it.  In a subshell,
# because a failed redirection on ":" ends a POSIX shell.
can_write() { ( : > "$1/.carplay_write_test" ) 2>/dev/null && rm -f "$1/.carplay_write_test"; }
READONLY=
if [ -n "$REPORT" ]; then
    # The M.I.B. card first, then any other card or stick, never the one that holds the maps.
    CARD=
    CARDS=${CP_REPORT_CARDS:-/fs/sda0 /fs/sdb0 /fs/usb0_0}      # override only for a host test
    for want in mod .; do
        for m in $CARDS; do
            [ -d "$m/$want" ] && [ ! -d "$m/navDatabase" ] || continue
            can_write "$m" && { CARD=$m; break 2; }
            mount -uw "$m" 2>/dev/null
            can_write "$m" && { CARD=$m; READONLY=$m; break 2; }
        done
    done
    [ -n "$CARD" ] || { echo "result=no_card"; exit 1; }
    # However the run ends, a card that was read-only is left that way.
    [ -z "$READONLY" ] || trap 'mount -ur "$READONLY" 2>/dev/null' 0
elif ! can_write "$CARD"; then
    for m in "$CARD" /fs/sda0 /fs/sdb0 /fs/usb0_0 /net/mmx/fs/sda0 /net/mmx/fs/sdb0 /net/mmx/fs/usb0_0; do
        [ -d "$m/mod" ] || continue
        mount -uw "$m" 2>/dev/null
        can_write "$m" && { CARD=$m; break; }
    done
fi
can_write "$CARD" || { echo "FAILED: card at $CARD is not writable"; exit 1; }

BASE=$CARD/carplay_logs
mkdir -p "$BASE" || { echo "FAILED mkdir $BASE"; exit 1; }
# Next number = highest existing save + 1 across both public and -private/-pending folders.
last=0
for d in "$BASE"/*; do
    v=${d##*/}
    v=${v%-private}
    v=${v%-pending}
    case $v in ''|*[!0-9]*) continue ;; esac
    while :; do case $v in 0?*) v=${v#0} ;; *) break ;; esac; done   # 008 is octal to ksh
    [ "$v" -gt "$last" ] && last=$v
done
n=$((last+1))
case $n in ?) NN=00$n ;; ??) NN=0$n ;; *) NN=$n ;; esac
FINAL=$BASE/$NN
OUT=$BASE/$NN-pending
PRIV=$BASE/$NN-private
trap 'rm -rf "$OUT"; exit 129' 1
trap 'rm -rf "$OUT"; exit 130' 2
trap 'rm -rf "$OUT"; exit 143' 15
mkdir "$OUT" "$PRIV" || { echo "FAILED mkdir $OUT"; exit 1; }
echo "custom.sh: saving CarPlay logs to $FINAL (staging in $OUT)"

run() {   # run <file> <command...>: best effort, output and errors into <file>
    f=$OUT/$1; shift
    "$@" > "$f" 2>&1 || echo "(exit $?)" >> "$f"
}

run_timed() {   # run_timed <secs> <file> <command...>: bounded best-effort capture (e.g. modifyE2P)
    _lim=$1; f=$OUT/$2; shift 2
    "$@" > "$f" 2>&1 &
    _p=$!; _rc=0; _i=0
    while kill -0 "$_p" 2>/dev/null && [ "$_i" -lt "$_lim" ]; do
        sleep 1 & _s=$!; wait "$_s" 2>/dev/null || true
        _i=$((_i + 1))
    done
    if kill -0 "$_p" 2>/dev/null; then
        kill "$_p" 2>/dev/null || true
        sleep 1
        kill -9 "$_p" 2>/dev/null || true
        wait "$_p" 2>/dev/null || true
        echo "(timed out after ${_lim}s)" >> "$f"
    else
        wait "$_p" 2>/dev/null || _rc=$?
        [ "$_rc" -ne 0 ] && echo "(exit $_rc)" >> "$f"
    fi
}

# redact <map file> <file...>: writes <file>.clean for each file.  Pass 1 collects the values,
# pass 2 replaces them everywhere, so a name found in one file is also cleaned in the others.
# Plain POSIX awk (compatible with the unit's GNU Awk 3.1.5): no {n} intervals, no gensub, no "delete array".
redact() {
    _map=$1; shift
    LC_ALL=C awk -v map="$_map" '
    function hex(n,   r) { r = ""; while (n-- > 0) r = r "[0-9A-Fa-f]"; return r }
    function word(c) { return c ~ /[0-9A-Za-z]/ }
    function word_u(c) { return c ~ /[0-9A-Za-z_]/ }
    function is_default_name(v) {
        return tolower(v) ~ /^(iphone|ipad|android|audi|carplay|null|none|true|false|unknown|<unknown>|localhost)$/
    }
    # Placeholder of a value; a new value gets the next number of its kind.
    function id(kind, value,   k) {
        k = kind SUBSEP value
        if (!(k in ids)) { ids[k] = "<" kind "-" (++count[kind]) ">"; print ids[k], value > map }
        return ids[k]
    }
    function digits(s) { s = tolower(s); gsub(/[:-]/, "", s); return s }
    # Broadcast, empty and multicast addresses belong to nobody.
    function shared(m) { return m == "ffffffffffff" || m == "000000000000" || m ~ /^(01005e|3333)/ }
    function trim_val(v) {
        gsub(/^[ \t"=:(]+|[ \t",;)]+$/, "", v)
        return v
    }
    function trim_ws(v) {
        gsub(/^[ \t\r]+|[ \t\r]+$/, "", v)
        return v
    }
    # Unwrap shell single-quoted strings like '"'"'O'"'"'\''Connor'"'"' -> O'\''Connor
    function unshell(v,   r, q) {
        v = trim_ws(v)
        q = substr(v, 1, 1)
        if (q == sq && substr(v, length(v), 1) == sq && length(v) >= 2) {
            r = substr(v, 2, length(v) - 2)
            gsub(sq "\\\\" sq sq, sq, r)
            return r
        }
        if (q == "\"" && substr(v, length(v), 1) == "\"" && length(v) >= 2) {
            return substr(v, 2, length(v) - 2)
        }
        return v
    }
    function learn(kind, v) {
        v = trim_val(v)
        if (length(v) < 1 || v ~ /^</) return ""
        if (kind == "name" && is_default_name(v)) return ""
        if (kind == "wifi" && tolower(v) ~ /^(null|none|true|false|unknown|<unknown>)$/) return ""
        if (!((kind SUBSEP v) in ids)) {
            id(kind, v)
            # Only add longer, non-numeric values to global text scan; short/numeric values
            # are still masked in place at their structured fields.
            if (length(v) >= 4 && v !~ /^[0-9]+$/) {
                values[++nvalues] = v; kinds[nvalues] = kind
            }
        }
        return ids[kind SUBSEP v]
    }
    function learn_raw(kind, v) {
        v = trim_ws(v)
        if (length(v) < 1 || v ~ /^</) return ""
        if (kind == "name" && is_default_name(v)) return ""
        if (kind == "wifi" && tolower(v) ~ /^(null|none|true|false|unknown|<unknown>)$/) return ""
        if (!((kind SUBSEP v) in ids)) {
            id(kind, v)
            if (length(v) >= 4 && v !~ /^[0-9]+$/) {
                values[++nvalues] = v; kinds[nvalues] = kind
            }
        }
        return ids[kind SUBSEP v]
    }
    # The text after "key" up to the closing quote, or to the next blank if there is none.
    # Inside single quotes, an apostrophe with a letter after it belongs to the name.
    function quoted(rest,   q) {
        sub(/^[ \t]*[:=]?[ \t]*/, "", rest)
        q = substr(rest, 1, 1)
        if (q == sq && match(rest, /^\047([^\047]|\047[^]\047 \t,;:.)}>"])*/)) return substr(rest, 2, RLENGTH - 1)
        if (q == "\"") { rest = substr(rest, 2); return substr(rest, 1, index(rest q, q) - 1) }
        sub(/[ \t,;].*$/, "", rest)
        return rest
    }
    function sort_values(   i, j, tv, tk) {
        for (i = 2; i <= nvalues; i++) {
            tv = values[i]; tk = kinds[i]; j = i - 1
            while (j >= 1 && length(values[j]) < length(tv)) {
                values[j + 1] = values[j]; kinds[j + 1] = kinds[j]; j--
            }
            values[j + 1] = tv; kinds[j + 1] = tk
        }
        sorted = 1
    }
    function collect(s,   rest, v, p1, p2, n) {
        if ((index(s, ":") && s ~ /[0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f]:/) ||
            (index(s, "-") && s ~ /[0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f]-/)) {
            rest = s
            while (match(rest, MAC)) {
                if (!shared(digits(substr(rest, RSTART, RLENGTH)))) {
                    macs[digits(substr(rest, RSTART, RLENGTH))] = 1; nmacs++
                }
                rest = substr(rest, RSTART + RLENGTH)
            }
        }
        # AirPlay sloginfo: "session started: From=<Owner> D=0x<12-hex-MAC>"
        if (index(s, "From=") && match(s, /From=[^ \t].*[ \t](D=0x|A=[0-9])/)) {
            rest = substr(s, RSTART + 5, RLENGTH - 5)
            sub(/[ \t]+(D=0x|A=[0-9]).*$/, "", rest)
            learn_raw("name", rest)
        }
        if (index(s, "D=0x") && match(s, /(^|[ \t])D=0x[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]([^0-9A-Fa-f]|$)/)) {
            v = substr(s, RSTART, RLENGTH)
            sub(/^.*D=0x/, "", v); sub(/[^0-9A-Fa-f].*$/, "", v)
            if (!shared(digits(v))) { macs[digits(v)] = 1; nmacs++ }
        }
        # Java handover: "plugged device (<usbName>) != active wireless device (<actName>);"
        if (index(s, "plugged device (") && index(s, ") != active wireless device (")) {
            p1 = index(s, "plugged device (") + 16
            rest = substr(s, p1)
            p2 = index(rest, ") != active wireless device (")
            if (p2 > 1) {
                learn_raw("name", substr(rest, 1, p2 - 1))
                rest = substr(rest, p2 + 29)
                p2 = index(rest, ");")
                if (p2 > 1) learn_raw("name", substr(rest, 1, p2 - 1))
            }
        } else if (match(s, /(plugged|wireless|wired|active) device \(/)) {
            rest = substr(s, RSTART + RLENGTH)
            p2 = index(rest, ")")
            if (p2 > 1) learn_raw("name", substr(rest, 1, p2 - 1))
        }
        # DNS-SD browse & resolve (wireless-daemon qnx_dns_sd.rs)
        if (index(s, "browse hit name=") && index(s, " type=")) {
            p1 = index(s, "browse hit name=") + 16
            rest = substr(s, p1)
            p2 = index(rest, " type=")
            if (p2 > 1) learn_raw("name", substr(rest, 1, p2 - 1))
        }
        if (index(s, "host=")) {
            rest = s
            while (match(rest, /(^|[ \t])host=[^ \t]+/)) {
                v = substr(rest, RSTART, RLENGTH)
                sub(/^[ \t]*host=/, "", v)
                if (v !~ /^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$/) learn_raw("name", v)
                rest = substr(rest, RSTART + RLENGTH)
            }
        }
        # dnsmasq DHCPACK/REQUEST(iface) ip mac hostname
        if (index(s, "DHCP") && match(s, /DHCP(ACK|REQUEST|OFFER|INFORM)\([^)]*\)[ \t]+[^ \t]+[ \t]+[^ \t]+[ \t]+[^ \t]+/)) {
            v = substr(s, RSTART, RLENGTH)
            sub(/^.*[ \t]/, "", v)
            if (v != "*" && v !~ /^[0-9.]+$/) learn_raw("name", v)
        }
        # Quoted/unquoted device/friendly/peer/phone/usb/host/client-host names
        if (s ~ /[Nn]ame|NAME/) {
            rest = s
            while (match(rest, /([Dd]evice|[Ff]riendly|[Pp]eer|[Pp]hone|[Uu]sb|[Hh]ost|client-host)[_ ]?([Nn]ame|NAME)[ \t]*[:= \t][ \t]*["\047]/)) {
                rest = substr(rest, RSTART + RLENGTH - 1); learn_raw("name", quoted(rest)); rest = substr(rest, 2)
            }
        }
        # ConMan sloginfo: "WLAN with SSID '\''Audi_MMI_NNNN'\'' started"
        if (index(s, "SSID") && match(s, /SSID[ \t]+("[^"]+"|\047([^\047]|\047[^]\047 \t,;:.)}>"])+\047)/)) {
            v = substr(s, RSTART, RLENGTH)
            sub(/^SSID[ \t]+[\047"]/, "", v); sub(/[\047"]$/, "", v)
            learn_raw("wifi", v)
        }
        # ifconfig: "\tssid MyHotspot" or "\tssid \"ABC\""
        if (match(s, /^[ \t]*ssid[ \t]+/)) {
            v = substr(s, RSTART + RLENGTH)
            sub(/[ \t]+(chan|nwkey|bssid|nwid|media|powersave).*$/, "", v)
            v = unshell(v)
            if (v != "") learn_raw("wifi", v)
        }
        # wpa_cli status: "^ssid=My Home Wifi"
        if (match(s, /^ssid=/)) {
            v = trim_ws(substr(s, 6))
            if (v != "") learn_raw("wifi", v)
        }
        # wpa_cli list_networks: "<id>\t<ssid>\t<bssid>\t<flags>"
        if (match(s, /^[0-9]+\t[^\t]+\t/)) {
            v = substr(s, RSTART, RLENGTH)
            sub(/^[0-9]+\t/, "", v); sub(/\t$/, "", v)
            learn_raw("wifi", v)
        }
        # Keyed SSID= / CP_SSID= (never BSSID)
        if (s ~ /(SSID|ssid)/) {
            rest = s
            while (match(rest, /(^|[^A-Za-z])(CP_)?(SSID|ssid)"?[ \t]*[:=][ \t]*/)) {
                rest = substr(rest, RSTART + RLENGTH)
                if (substr(rest, 1, 1) == sq) {
                    v = rest; sub(/[ \t]+(chan|bssid|wpa_|psk|pass|CP_).*$/, "", v)
                    learn_raw("wifi", unshell(v))
                } else {
                    learn_raw("wifi", quoted(rest))
                }
            }
        }
    }
    # Replace every match of re (not glued to a letter or digit) by a placeholder of that kind.
    function swap(s, re, kind,   out, v) {
        out = ""
        while (match(s, re)) {
            v = substr(s, RSTART, RLENGTH)
            if (word(substr(s, RSTART + RLENGTH, 1)) || (RSTART > 1 && word(substr(s, RSTART - 1, 1))) || !valid(kind, v)) {
                if (v ~ /[^0-9A-Za-z]/) { out = out substr(s, 1, RSTART); s = substr(s, RSTART + 1); continue }
                out = out substr(s, 1, RSTART + RLENGTH - 1); s = substr(s, RSTART + RLENGTH)      # a longer word: skip it whole
                if (match(s, /^[0-9A-Za-z]+/)) { out = out substr(s, 1, RLENGTH); s = substr(s, RLENGTH + 1) }
                continue
            }
            out = out substr(s, 1, RSTART - 1) id(kind, kind == "mac" ? digits(v) : v)
            s = substr(s, RSTART + RLENGTH)
        }
        return out s
    }
    function valid(kind, v,   colons, t) {
        if (kind == "mac") return length(digits(v)) == 12 && !shared(digits(v)) && (v ~ /[:-]/ || (digits(v) in macs))
        if (kind == "ipv6") {
            t = v; sub(/%.*$/, "", t)
            if (t == "::" || t == "::1") return 0
            if (index(t, "::")) return 1
            colons = gsub(/:/, ":", t)
            return colons == 7
        }
        if (kind == "vin") return v ~ /[A-Z]/ && v ~ /[0-9][0-9][0-9][0-9][0-9]$/
        if (kind == "tel") return length(v) >= 10 && length(v) <= 16
        return 1
    }
    # Keep the key, drop the value.  With want, only a value that looks like it.
    # With to_eol=1, unquoted values run to the end of the line (for passphrases with spaces).
    function drop(s, re, want, to_eol,   out, v) {
        out = ""
        while (match(s, re)) {
            if (want != "" && substr(s, RSTART + RLENGTH) !~ want) {
                out = out substr(s, 1, RSTART + RLENGTH - 1); s = substr(s, RSTART + RLENGTH); continue
            }
            v = substr(s, RSTART, RLENGTH); out = out substr(s, 1, RSTART + RLENGTH - 1); s = substr(s, RSTART + RLENGTH)
            v = substr(v, length(v), 1)
            if (v == "\"" || v == sq) { v = index(s, v); s = v ? substr(s, v) : "" }
            else if (to_eol) { s = "" }
            else sub(/^[^ \t,;)}]*/, "", s)
            out = out "<removed>"
        }
        return out s
    }
    # Structured in-place masking (handles short <4-char names/SSIDs, spaces, nested parens, shell quotes).
    function clean_structured(s,   p1, p2, pre, mid, post, v, rep, rest, out, q) {
        # AirPlay sloginfo: From=<Owner> D=0x<12-hex-MAC>
        if (index(s, "From=") && match(s, /From=[^ \t].*[ \t](D=0x|A=[0-9])/)) {
            pre = substr(s, 1, RSTART + 4)
            rest = substr(s, RSTART + 5)
            if (match(rest, /[ \t]+(D=0x|A=[0-9])/)) {
                v = substr(rest, 1, RSTART - 1)
                rep = learn_raw("name", v)
                if (rep != "") s = pre rep substr(rest, RSTART)
            }
        }
        if (index(s, "D=0x") && match(s, /(^|[ \t])D=0x[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]([^0-9A-Fa-f]|$)/)) {
            pre = substr(s, 1, RSTART - 1)
            mid = substr(s, RSTART, RLENGTH)
            post = substr(s, RSTART + RLENGTH)
            p1 = index(mid, "D=0x") + 4
            v = substr(mid, p1, 12)
            if (!shared(digits(v)))
                s = pre substr(mid, 1, p1 - 1) id("mac", digits(v)) substr(mid, p1 + 12) post
        }
        # Java handover: plugged device (<v1>) != active wireless device (<v2>);
        if (index(s, "plugged device (") && index(s, ") != active wireless device (")) {
            p1 = index(s, "plugged device (") + 16
            pre = substr(s, 1, p1 - 1)
            rest = substr(s, p1)
            p2 = index(rest, ") != active wireless device (")
            if (p2 > 1) {
                v = substr(rest, 1, p2 - 1)
                rep = learn_raw("name", v); if (rep == "") rep = v
                rest = substr(rest, p2 + 29)
                p2 = index(rest, ");")
                if (p2 > 1) {
                    mid = substr(rest, 1, p2 - 1)
                    post = substr(rest, p2)
                    q = learn_raw("name", mid); if (q == "") q = mid
                    s = pre rep ") != active wireless device (" q post
                }
            }
        }
        # DNS-SD browse hit name=<name> type=
        if (index(s, "browse hit name=") && index(s, " type=")) {
            p1 = index(s, "browse hit name=") + 16
            pre = substr(s, 1, p1 - 1)
            rest = substr(s, p1)
            p2 = index(rest, " type=")
            if (p2 > 1) {
                v = substr(rest, 1, p2 - 1)
                rep = learn_raw("name", v)
                if (rep != "") s = pre rep substr(rest, p2)
            }
        }
        # DNS-SD host=<name>
        if (index(s, "host=")) {
            out = ""; rest = s
            while (match(rest, /(^|[ \t])host=[^ \t]+/)) {
                v = substr(rest, RSTART, RLENGTH)
                p1 = index(v, "host=") + 5
                mid = substr(v, p1)
                if (mid !~ /^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$/) {
                    rep = learn_raw("name", mid)
                    if (rep != "") v = substr(v, 1, p1 - 1) rep
                }
                out = out substr(rest, 1, RSTART - 1) v
                rest = substr(rest, RSTART + RLENGTH)
            }
            s = out rest
        }
        # dhcpd.leases: client-hostname "<name>" and octal uid "\001..."
        if (index(s, "client-hostname") && match(s, /client-hostname[ \t]+"[^"]+"/)) {
            pre = substr(s, 1, RSTART - 1)
            mid = substr(s, RSTART, RLENGTH)
            post = substr(s, RSTART + RLENGTH)
            p1 = index(mid, "\"")
            v = substr(mid, p1 + 1, length(mid) - p1 - 1)
            rep = learn_raw("name", v)
            if (rep != "") s = pre substr(mid, 1, p1) rep "\"" post
        }
        if (index(s, "uid \"\\") && match(s, /uid[ \t]+"\\[0-9]([^"\\]|\\.)*"/)) {
            s = substr(s, 1, RSTART - 1) "uid \"<removed>\"" substr(s, RSTART + RLENGTH)
        }
        # dnsmasq: DHCPACK/REQUEST(uap0) ip mac hostname
        if (index(s, "DHCP") && match(s, /DHCP(ACK|REQUEST|OFFER|INFORM)\([^)]*\)[ \t]+[^ \t]+[ \t]+[^ \t]+[ \t]+[^ \t]+/)) {
            pre = substr(s, 1, RSTART - 1)
            mid = substr(s, RSTART, RLENGTH)
            post = substr(s, RSTART + RLENGTH)
            v = mid; sub(/^.*[ \t]/, "", v)
            if (v != "*" && v !~ /^[0-9.]+$/) {
                rep = learn_raw("name", v)
                if (rep != "") s = pre substr(mid, 1, length(mid) - length(v)) rep post
            }
        }
        # ConMan sloginfo: SSID '\''Audi_MMI_NNNN'\''
        if (index(s, "SSID") && match(s, /SSID[ \t]+("[^"]+"|\047([^\047]|\047[^]\047 \t,;:.)}>"])+\047)/)) {
            pre = substr(s, 1, RSTART - 1)
            mid = substr(s, RSTART, RLENGTH)
            post = substr(s, RSTART + RLENGTH)
            q = substr(mid, length(mid), 1)
            v = mid; sub(/^SSID[ \t]+[\047"]/, "", v); sub(/[\047"]$/, "", v)
            rep = learn_raw("wifi", v)
            if (rep != "") s = pre "SSID " q rep q post
        }
        # ifconfig: \tssid MyHotspot
        if (match(s, /^[ \t]*ssid[ \t]+/)) {
            pre = substr(s, 1, RSTART + RLENGTH - 1)
            rest = substr(s, RSTART + RLENGTH)
            post = ""
            if (match(rest, /[ \t]+(chan|nwkey|bssid|nwid|media|powersave)/)) {
                post = substr(rest, RSTART); rest = substr(rest, 1, RSTART - 1)
            }
            v = unshell(rest)
            if (v != "") {
                rep = learn_raw("wifi", v)
                if (rep != "") s = pre rep post
            }
        }
        # wpa_cli status: ^ssid=<rest of line>
        if (match(s, /^ssid=/)) {
            v = trim_ws(substr(s, 6))
            if (v != "") {
                rep = learn_raw("wifi", v)
                if (rep != "") s = "ssid=" rep
            }
        }
        # wpa_cli list_networks: <id>\t<ssid>\t<bssid>\t<flags>
        if (match(s, /^[0-9]+\t[^\t]+\t/)) {
            mid = substr(s, RSTART, RLENGTH)
            post = substr(s, RSTART + RLENGTH)
            p1 = index(mid, "\t")
            v = substr(mid, p1 + 1, length(mid) - p1 - 1)
            rep = learn_raw("wifi", v)
            if (rep != "") s = substr(mid, 1, p1) rep "\t" post
        }
        # wireless_carplay.env: CP_SSID=... (including shell-escaped '\'' quotes)
        if (index(s, "CP_SSID=") && match(s, /(^|[ \t])(export[ \t]+)?CP_SSID=/)) {
            pre = substr(s, 1, RSTART + RLENGTH - 1)
            rest = substr(s, RSTART + RLENGTH)
            v = unshell(rest)
            if (v != "") {
                rep = learn_raw("wifi", v)
                if (rep != "") s = pre sq rep sq
            }
        }
        # Generic quoted device/friendly/peer/phone/usb/host names (including short <4 or numeric)
        if (s ~ /[Nn]ame|NAME/) {
            out = ""; rest = s
            while (match(rest, /([Dd]evice|[Ff]riendly|[Pp]eer|[Pp]hone|[Uu]sb|[Hh]ost)[_ ]?([Nn]ame|NAME)"?[ \t]*[:=][ \t]*("[^"]+"|\047([^\047]|\047[^]\047 \t,;:.)}>"])+\047)/)) {
                pre = substr(rest, 1, RSTART - 1)
                mid = substr(rest, RSTART, RLENGTH)
                post = substr(rest, RSTART + RLENGTH)
                q = substr(mid, length(mid), 1)
                if (match(mid, /[:=][ \t]*["\047]/)) {
                    p1 = RSTART + RLENGTH - 1
                    v = substr(mid, p1 + 1, length(mid) - p1 - 1)
                    rep = learn_raw("name", v)
                    if (rep != "") mid = substr(mid, 1, p1) rep q
                }
                out = out pre mid
                rest = post
            }
            s = out rest
        }
        # Generic short quoted SSID="ABC" or JSON "ssid":"Net" (where <4 chars skipped global learn)
        if (s ~ /(^|[^A-Za-z])(SSID|ssid)"?[ \t]*[:=][ \t]*[\047"]/ && match(s, /(^|[^A-Za-z])(SSID|ssid)"?[ \t]*[:=][ \t]*("[^"]+"|\047([^\047]|\047[^]\047 \t,;:.)}>"])+\047)/)) {
            pre = substr(s, 1, RSTART - 1)
            mid = substr(s, RSTART, RLENGTH)
            post = substr(s, RSTART + RLENGTH)
            q = substr(mid, length(mid), 1)
            if (match(mid, /[:=][ \t]*[\047"]/)) {
                p1 = RSTART + RLENGTH - 1
                v = substr(mid, p1 + 1, length(mid) - p1 - 1)
                rep = learn_raw("wifi", v)
                if (rep != "") s = pre substr(mid, 1, p1) rep q post
            }
        }
        # Destinations bounded by known trailing fields (handles embedded quotes/apostrophes)
        if (index(s, "dest=\"") && index(s, "\" lane_event=")) {
            p1 = index(s, "dest=\"") + 6
            rest = substr(s, p1)
            p2 = index(rest, "\" lane_event=")
            if (p2 >= 1) s = substr(s, 1, p1 - 1) "<removed>" substr(rest, p2)
        }
        if (index(s, "Destination details: name=" sq) && index(s, sq " lat=")) {
            p1 = index(s, "Destination details: name=" sq) + 27
            rest = substr(s, p1)
            p2 = index(rest, sq " lat=")
            if (p2 >= 1) s = substr(s, 1, p1 - 1) "<removed>" substr(rest, p2)
        }
        return s
    }
    function clean(s,   i, p, out, prev, nextc, vlen) {
        if (!sorted) sort_values()
        s = clean_structured(s)
        for (i = 1; i <= nvalues; i++) {
            if (!index(s, values[i])) continue
            vlen = length(values[i]); out = ""
            while (p = index(s, values[i])) {
                prev = (p > 1) ? substr(s, p - 1, 1) : ""
                nextc = substr(s, p + vlen, 1)
                if (word_u(prev) || prev == "<" || word_u(nextc) || nextc == "=") {
                    out = out substr(s, 1, p + vlen - 1)
                } else {
                    out = out substr(s, 1, p - 1) id(kinds[i], values[i])
                }
                s = substr(s, p + vlen)
            }
            s = out s
        }
        # Literal /.../ pre-guards are compiled once by GNU Awk 3.1.5 (unlike dynamic regex strings).
        if (index(s, ":")) {
            if (index(s, "::") || s ~ /[0-9A-Fa-f]:[0-9A-Fa-f]+:[0-9A-Fa-f]+:[0-9A-Fa-f]+:/)
                s = swap(s, IPV6, "ipv6")
            if (s ~ /[0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f]:/)
                s = swap(s, MAC, "mac")
        }
        if (index(s, "-") && s ~ /[0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f]-/)
            s = swap(s, MAC, "mac")
        if (nmacs > 0 && s ~ /[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]/)
            s = swap(s, HEX12, "mac")
        if (index(s, "-") && s ~ /[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]/)
            s = swap(s, UDID, "udid")
        if (s ~ /[A-Z0-9][0-9][0-9][0-9][0-9][0-9]/) s = swap(s, VIN, "vin")
        if (s ~ /[.]VIN|IMSI|IMEI|imsi|imei/) {
            s = drop(s, "(-D[A-Za-z0-9_.-]*[.](VIN|IMSI|IMEI)|(^|[^A-Za-z])(IMSI|IMEI|imsi|imei))\"?[ \t]*[:=][ \t]*[\"\047]?", "", 0)
        }
        if (index(s, "@")) s = swap(s, "[A-Za-z0-9._%-]+@[A-Za-z0-9-]+[.][A-Za-z][A-Za-z.]+", "mail")
        if (index(s, "+")) s = swap(s, "[+][1-9][0-9]+", "tel")
        if (s ~ /[Ss]erial|SERIAL/) {
            s = drop(s, "[A-Za-z0-9_]*([Ss]erial|SERIAL)([_ ]?([Nn]umber|[Nn]um|[Nn]o)|#)?\"?[ \t]*[:=][ \t]*[\"\047]?", "^[^0-9]|^[0-9]+[A-Za-z_-]|^[0-9][0-9][0-9][0-9][0-9][0-9][0-9]", 0)
        }
        if (s ~ /[Pp]ass|PASS|[Pp]sk|PSK/) {
            s = drop(s, "([Pp]ass(word|phrase|wd)|(^|[^A-Za-z])PASS(WORD|PHRASE|WD)?|[Pp]sk|PSK)[A-Za-z0-9_]*\"?[ \t]*[:=][ \t]*[\"\047]?", "", 1)
        }
        if (s ~ /[Ll]at|[Ll]on|[Ll]ng/) {
            s = drop(s, "(^|[^A-Za-z])([Ll]at|[Ll]on|[Ll]ng)(itude|gitude)?\"?[ \t]*[:=][ \t]*[\"\047]?", "^-?[0-9]+[.][0-9]", 0)
        }
        if (s ~ /[Dd]est/) {
            s = drop(s, "(^|[^A-Za-z])[Dd]est(ination)?(Name)?=\"", "", 0)
            s = drop(s, "Destination details: name=\047", "", 0)
        }
        if (index(s, "$G")) gsub(/[$]G[A-Z](GGA|RMC|GLL|GNS),[^ \t"]*/, "<position>", s)
        return s
    }
    BEGIN {
        sq = sprintf("%c", 39)
        MAC = hex(2) "[:-]" hex(2) "[:-]" hex(2) "[:-]" hex(2) "[:-]" hex(2) "[:-]" hex(2)
        # "+" and not hex(1) hex(1)"?"...: mawk 1.3.4 stops a match early after such a chain of "?".
        HEXS = "[0-9A-Fa-f]+"
        IPV6 = "(" HEXS "(:" HEXS ")*::(" HEXS "(:" HEXS ")*)?|" HEXS ":" HEXS ":" HEXS ":" HEXS ":" HEXS ":" HEXS ":" HEXS ":" HEXS ")(%[A-Za-z0-9_.-]+)?"
        HEX12 = hex(12)
        UDID = hex(8) "-" hex(16)
        VIN = ""; for (i = 0; i < 17; i++) VIN = VIN "[A-HJ-NPR-Z0-9]"
        nmacs = 0; sorted = 0
        printf "" > map
    }
    pass == 1 { collect($0); next }
    FNR == 1 {
        if (out && close(out) != 0) exit 1
        out = FILENAME ".clean"
    }
    { print clean($0) > out }
    END {
        if (out && close(out) != 0) exit 1
        if (close(map) != 0) exit 1
    }
    ' pass=1 "$@" pass=2 "$@"
}

# ---- what the unit looks like right now ----
{
    echo "save        $NN"
    echo "date        $(date 2>&1)"
    echo "verbose     $( [ -e /mnt/app/carplay_verbose ] || [ -e "$SRC/carplay_verbose" ] && echo on || echo off) (before this run)"
    echo "startupFlag $( [ -e "$SRC/startupFinishedFlag" ] && echo present || echo absent)"
    echo "card        $CARD"
    echo "script      $D/${0##*/}"
} > "$OUT/info.txt"
run uname.txt uname -a
run pidin_ar.txt pidin ar
run pidin_info.txt pidin info
run mount.txt mount
run df.txt df -k
run ifconfig.txt ifconfig -a
run netstat_rn.txt netstat -rn
run netstat_an.txt netstat -an
run pf_rules.txt pfctl -sr
run sloginfo_mmx.txt sloginfo
run sloginfo_rcc.txt on -f rcc sloginfo
run hooks_ls.txt ls -la /mnt/app/root/hooks /mnt/app/eso/hmi/lsd/jars /mnt/app/eso/bin/apps/smartphone_integrator /mnt/app/armle/lib/dll/deva-ctrl-qc.so
run wireless_ls.txt ls -la /mnt/app/root/si-wireless /mnt/app/root/hooks/mfi /mnt/app/eso/bin/apps/btstack /mnt/app/eso/bin/apps/btstack.carplay-stock /mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock /mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so /mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so.carplay-stock /sbin/io-pkt-v6-hc /mnt/app/eso/lib/libairplay.so /mnt/app/eso/lib/libdm_modMain.so /mnt/app/root/rc.local /mnt/app/root/rc.local.carplay-stock /mnt/app/root/rc.local.carplay-created /mnt/system/etc/boot/boot.sh /mnt/system/etc/boot/boot.sh.carplay-stock /mnt/persist/carplay /mnt/persist/carplay/pairing /ramdisk/var/run
run carplay_stock_ls.txt find /mnt/app /mnt/system -name '*.carplay-stock' -o -name '*.carplay-created' -o -name '*.si-wireless-*'
run tmp_ls.txt ls -la "$SRC/"     # /tmp is a symlink to /dev/shmem: list what it points at
run cores_ls.txt ls -la /mnt/ota/system/core
run_timed 10 e2p_train.txt on -f rcc /usr/apps/modifyE2P r 3A0 19     # firmware train, ASCII bytes
run_timed 10 e2p_amp.txt on -f rcc /usr/apps/modifyE2P r FC 1         # amplifier coding
run_timed 10 e2p_coding.txt on -f rcc /usr/apps/modifyE2P r F1 19     # 5F long coding (25 bytes, 0xF1..0x109; byte 19 = 0x104)
run dio_env.txt pidin -p dio_manager env                       # the LD_PRELOAD dio really runs with
run si_env.txt pidin -p smartphone_integrator env
run si_mem.txt pidin -p smartphone_integrator mem
run btstack_mem.txt pidin -p btstack mem
run wireless_daemon.txt pidin -p wireless-daemon arguments
# Wireless AP state (read-only queries only; never scan channels; redact PSK)
{
    echo "=== sys_cfg_bss_status ==="
    uaputl -i uap0 sys_cfg_bss_status 2>&1 || true
    echo "=== sta_list ==="
    uaputl -i uap0 sta_list 2>&1 || true
    echo "=== getlog ==="
    uaputl -i uap0 getlog 2>&1 || true
    echo "=== sys_cfg_custom_ie ==="
    uaputl -i uap0 sys_cfg_custom_ie 2>&1 || true
    echo "=== sys_config (PSK redacted) ==="
    uaputl -i uap0 sys_config 2>&1 | sed -e 's/\([Pp]ass[^=]*=\).*/\1<redacted>/' -e 's/\(PSK[^=]*=\).*/\1<redacted>/' || true
} > "$OUT/uap0_state.txt" 2>&1
# Passive interface counters and mlan0 station state (always safe, time-bounded)
run_timed 5 uap0_netstat.txt netstat -I uap0 -i
run_timed 5 mlan0_status.txt wpa_cli -p /var/run/wpa_supplicant -i mlan0 status
run_timed 5 mlan0_networks.txt wpa_cli -p /var/run/wpa_supplicant -i mlan0 list_networks
# Active radio power/802.11d probes: require a fresh, successful, parseable
# netstat -an snapshot confirming no active AirPlay :5000/:7000 session (fail-closed
# when idle status is unknown) to avoid stacking SD8787 commands during streaming (#205).
run_timed 5 uap0_idle_netstat.txt netstat -an
if [ ! -s "$OUT/uap0_idle_netstat.txt" ] \
    || grep -Eq '\(exit |timed out after ' "$OUT/uap0_idle_netstat.txt" \
    || ! grep -Eq '^(tcp|udp|Active|Proto)' "$OUT/uap0_idle_netstat.txt"; then
    echo "skipped: idle status unknown (fresh netstat unavailable or unparseable)" > "$OUT/uap0_radio_diag.txt"
elif grep -Eq '(\.|:)(5000|7000)[[:space:]].*ESTABLISHED' "$OUT/uap0_idle_netstat.txt"; then
    echo "skipped: active AirPlay session" > "$OUT/uap0_radio_diag.txt"
else
    run_timed 5 uap0_tx_power.txt uaputl -i uap0 sys_cfg_tx_power
    run_timed 5 uap0_80211d.txt uaputl -i uap0 sys_cfg_80211d
fi
# Sanitized wireless_carplay.env (keep topology/MAC/IP/model, redact Wi-Fi passphrase)
for _wdir in /mnt/persist/carplay /mnt/persist/mhi2q-carplay; do
    if [ -f "$_wdir/wireless_carplay.env" ]; then
        sed -e 's/\(PASS[^=]*=\).*/\1<redacted>/' -e 's/\(PSK[^=]*=\).*/\1<redacted>/' -e 's/\(KEY[^=]*=\).*/\1<redacted>/' "$_wdir/wireless_carplay.env" > "$OUT/wireless_env_redacted.txt" 2>&1
        break
    fi
done
if [ -f /tmp/uaputl.cfg ]; then
    sed -e 's/\([Pp]ass[^=]*=\).*/\1<redacted>/' -e 's/\(PSK[^=]*=\).*/\1<redacted>/' /tmp/uaputl.cfg > "$OUT/uaputl_cfg_redacted.txt" 2>&1
fi
for _wdir in /mnt/persist/carplay /mnt/persist/mhi2q-carplay; do
    if [ -f "$_wdir/wireless_policy.conf" ]; then
        cp "$_wdir/wireless_policy.conf" "$OUT/wireless_policy.conf" 2>/dev/null || true
        break
    fi
done
if [ -f /mnt/persist/carplay/wifi_internet ]; then
    cp /mnt/persist/carplay/wifi_internet "$OUT/wifi_internet.txt" 2>/dev/null || true
fi
# Binary fingerprints so we can reproduce exact firmware and mod binaries offline
{
    for b in /mnt/app/eso/bin/apps/btstack \
             /mnt/app/eso/bin/apps/btstack.carplay-stock \
             /mnt/app/eso/bin/apps/smartphone_integrator \
             /mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock \
             /mnt/app/root/si-wireless/smartphone_integrator \
             /mnt/app/root/si-wireless/libsi_adapter.so \
             /mnt/app/root/si-wireless/si_startup \
             /mnt/app/root/hooks/libcarplay_hook.so \
             /mnt/app/root/hooks/libcarplay_apac.so \
             /mnt/app/root/hooks/wireless-daemon \
             /mnt/app/root/hooks/wireless_runtime \
             /mnt/app/root/hooks/dio_owner_exec \
             /mnt/app/root/hooks/mdns_probe \
             /mnt/app/root/hooks/wireless_autoconf \
             /mnt/app/root/hooks/maneuver_render \
             /mnt/app/root/hooks/altscreen_render \
             /mnt/app/eso/hmi/lsd/jars/carplay_hook.jar \
             /mnt/app/eso/hmi/lsd/jars/carplay_hook_cn.jar \
             /mnt/app/eso/lib/libairplay.so \
             /mnt/app/eso/lib/libairplay.so.carplay-stock \
             /mnt/app/eso/lib/libdm_modMain.so \
             /mnt/app/eso/lib/libdm_modMain.so.carplay-stock \
             /mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so \
             /mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so.carplay-stock \
             /sbin/io-pkt-v6-hc \
             /mnt/app/armle/lib/dll/deva-ctrl-qc.so \
             /mnt/app/armle/usr/sbin/mcd; do
        [ -f "$b" ] || continue
        if command -v openssl >/dev/null 2>&1; then
            openssl dgst -sha256 "$b" 2>&1
        else
            cksum "$b" 2>&1
        fi
    done
} > "$OUT/binary_hashes.txt" 2>&1
# leftovers of other CarPlay mods: they preload their own libraries into dio
run foreign_ls.txt ls -la /mnt/app /mnt/app/root
run foreign_find.txt find /mnt/app /mnt/system -name 'mibr-*' -o -name '*altscreen*' -o -name '*carplaycluster*'

# ---- logs and captures from /tmp (never the shared-memory objects also living there) ----
mkdir "$OUT/tmp" "$PRIV/tmp"
for f in "$SRC"/*.log "$SRC"/*.log.* "$SRC"/carplay_* "$SRC"/spatial_* "$SRC"/*.pid "$SRC"/mhi2q_* "$SRC"/dhcpd.leases; do
    [ -f "$f" ] || continue
    case $f in *.bplist|*.bin|*.png|*.jpg|*.jpeg) to=$PRIV/tmp ;; *) to=$OUT/tmp ;; esac
    cp "$f" "$to/" 2>/dev/null || echo "copy failed: $f" >> "$OUT/info.txt"
done

# ---- configs we patch ----
mkdir "$OUT/config"
for f in /mnt/system/etc/eso/production/dio_manager.json \
         /mnt/system/etc/eso/production/smartphone_integrator.json \
         /mnt/system/etc/pf.conf /mnt/system/etc/pf.ecm0.conf \
         /mnt/system/etc/pf.mlan0.conf /mnt/system/etc/pf.ppp0.conf \
         /mnt/system/etc/usblauncher_otg.lua* \
         /mnt/system/etc/scripts/startncm.sh* /mnt/system/etc/scripts/stopncm.sh* \
         /mnt/app/root/rc.local /mnt/system/etc/boot/boot.sh \
         /mnt/app/root/hooks/carplay.env \
         /mnt/app/root/hooks/carplay_startup.sh \
         /mnt/app/root/hooks/wireless_si_runtime.sh \
         /mnt/app/root/hooks/pf_reload_wireless.sh \
         /mnt/app/root/hooks/airplay210.profile; do
    [ -f "$f" ] && cp "$f" "$OUT/config/" 2>/dev/null
done

# ---- SI's own dumps at a CarPlay failure (sloginfo of that moment): the newest five ----
mkdir "$PRIV/si_errors"
i=0
for f in $(ls -t "$SRC"/smartphone_integrator_error_*.tar.gz 2>/dev/null); do
    [ $i -lt 5 ] || break
    cp "$f" "$PRIV/si_errors/" 2>/dev/null && i=$((i+1))
done

# ---- every crash dump and freeze log (the dumper writes them to /mnt/ota/system/core) ----
# A whole-MMI freeze needs j9/gemib/pc too, not only ours.  The dir survives reboots and
# fills up to ~16 MB, so a file the previous save already holds (same name and size) is
# skipped: two saves still fit one GitHub attachment.  The unit has no cmp.
CORE=${CP_CORE_SRC:-/mnt/ota/system/core}
case $last in ?) PREV=$BASE/00$last ;; ??) PREV=$BASE/0$last ;; *) PREV=$BASE/$last ;; esac
mkdir "$PRIV/core"
for f in "$CORE"/*; do
    [ -f "$f" ] && [ -s "$f" ] || continue          # also skips the empty EBNavFreezeLog.N slots
    for p in "$PREV-private/core/${f##*/}" "$PREV/core/${f##*/}"; do      # the second: older saves
        [ -f "$p" ] && [ "$(wc -c < "$p")" = "$(wc -c < "$f")" ] && continue 2
    done
    cp "$f" "$PRIV/core/" 2>/dev/null
done

# ---- clean every text file ----
echo "custom.sh: replacing names, addresses and places..."
set --
for f in "$OUT"/* "$OUT"/tmp/* "$OUT"/config/*; do
    [ -f "$f" ] && [ -s "$f" ] || continue
    case $f in *.csv|*.pid) continue ;; esac
    set -- ${1+"$@"} "$f"
done
redact_rc=0
if [ "$#" -gt 0 ]; then
    redact "$PRIV/placeholders.txt" "$@" < /dev/null || redact_rc=$?
fi
left=0
failed_remove=0
for f in ${1+"$@"}; do
    # Accept a cleaned file only when awk exited cleanly and wrote a non-empty full output.
    if [ "$redact_rc" = 0 ] && [ -s "$f.clean" ] && [ "$(wc -l < "$f.clean")" -ge "$(wc -l < "$f")" ]; then
        if mv -f "$f.clean" "$f"; then
            continue
        fi
    fi
    rm -f "$f.clean"
    left=$((left+1))
    rel=${f#"$OUT/"}
    case $rel in
        */*) mkdir -p "$PRIV/uncleaned/${rel%/*}" 2>/dev/null || true ;;
        *)   mkdir -p "$PRIV/uncleaned" 2>/dev/null || true ;;
    esac
    if ! mv -f "$f" "$PRIV/uncleaned/$rel" 2>/dev/null; then
        rm -f "$f" || failed_remove=$((failed_remove+1))
    fi
done
[ "$left" = 0 ] || echo "WARN $left file(s) could not be cleaned: see $PRIV/uncleaned"
echo "cleaned     $(($# - left)) of $# text files, the rest is in $NN-private" >> "$OUT/info.txt"
{
    echo "Do not publish this folder. It holds what could not be cleaned: crash dumps (a copy of"
    echo "a program's memory), diagnostic archives, opaque captures, and the placeholder map."
    echo "Send a file of it to the developer only when asked for it, and privately."
} > "$PRIV/README.txt"

sync
if [ "$failed_remove" -ne 0 ]; then
    echo "FAILED: could not remove $failed_remove uncleaned file(s) from $OUT; do not upload $OUT"
    exit 1
fi
if ! mv "$OUT" "$FINAL"; then
    echo "FAILED: could not publish $FINAL from $OUT; do not upload incomplete logs"
    exit 1
fi
trap - 1 2 15

# ---- switch the full diagnostics on for the next CarPlay session ----
if ( : > "$SRC/carplay_verbose" ) 2>/dev/null; then
    echo "verbose on: $SRC/carplay_verbose (hook: next phone connect; cluster renderer: now)"
else
    echo "WARN could not create $SRC/carplay_verbose"
fi
echo "DONE: $FINAL (attach this one), $PRIV (keep this one)"
echo "Reconnect the phone, use CarPlay, then run this again to save the verbose session."
[ -z "$REPORT" ] || echo "result=saved"
