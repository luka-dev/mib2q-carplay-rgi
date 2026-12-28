# upmix_lang_test.py - deploy/lang/upmix_lang.py on a synthetic lang_data.zip:
# slots 1000..1054 in every Sound locale (incl. SoundProcessingMenu 1010..1054),
# slots 1500..1608 in every Connectivity locale (incl. 5.1.2 hints, Assign App, Dest Sharing, Map View, Touchpad/Buttons, Cluster Scale, Wired Reminder, Cursor Click Options, Hidden SSID Warning, Navigation Prompt Mixing),
# Off from slot 303, uk/ua alias, English for an unknown locale, other entries
# byte-identical, idempotent, someone else's text in the slots never overwritten.
# python3 tests/upmix_lang_test.py
import ast, os, re, sys, tempfile
here = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(here, "..", "deploy", "lang"))
import ldzip, upmix_lang

def table(off):
    strs = ["s%d" % i for i in range(897)]
    strs[303] = off
    return ldzip.d_pack(strs, bytearray(897))

def build(path):
    names, meta, raw = [], {}, {}
    for name, body in [("resources/HMIToneEvoHigh/strings_ru_RU.data", table("vykl")),
                       ("resources/HMIToneEvoHigh/strings_uk_UA.data", table("vymk")),
                       ("resources/HMIToneEvoHigh/strings_ua_UA.data", table("vymk")),
                       ("resources/HMIToneEvoHigh/strings_xx_XX.data", table("Off")),
                       ("resources/HMIConnectivityEvoHigh/strings_ru_RU.data", table("cm_ru")),
                       ("resources/HMIConnectivityEvoHigh/strings_uk_UA.data", table("cm_uk")),
                       ("resources/HMIConnectivityEvoHigh/strings_ua_UA.data", table("cm_ua")),
                       ("resources/HMICarEvoHigh/strings_ru_RU.data", table("car"))]:
        names.append(name); raw[name] = body; meta[name] = (0, ldzip.crc32(body), len(body))
    open(path, "wb").write(ldzip.zip_write(names, meta, raw))

def strings(path, name):
    names, meta, raw = ldzip.zip_read(open(path, "rb").read())
    return ldzip.d_unpack(raw[name])[0], raw

d = tempfile.mkdtemp(); z = os.path.join(d, "lang_data.zip")
build(z)
car_before = strings(z, "resources/HMICarEvoHigh/strings_ru_RU.data")[1]["resources/HMICarEvoHigh/strings_ru_RU.data"]
assert upmix_lang.patch(z) == 0

ru, raw = strings(z, "resources/HMIToneEvoHigh/strings_ru_RU.data")
assert ru[1000:1009] == ["CarPlay UpMix", "vykl"] + upmix_lang.LEVELS["ru"] + upmix_lang.SURROUND_EXTRAS["ru"] + [upmix_lang.CM_TEXTS["ru"][0]], ru[1000:1009]
assert ru[1009] == ""
assert ru[1010:1055] == upmix_lang.SOUND_PROC_TEXTS["ru"], ru[1010:1055]
assert len(ru) == 1055
assert ru[897:1000] == [""] * 103 and ru[:897] == strings(z, "resources/HMIToneEvoHigh/strings_ru_RU.data")[0][:897]

# uk_UA and ua_UA both resolve to Ukrainian across Tone and Connectivity
uk_tone = strings(z, "resources/HMIToneEvoHigh/strings_uk_UA.data")[0]
ua_tone = strings(z, "resources/HMIToneEvoHigh/strings_ua_UA.data")[0]
assert uk_tone[1010:1055] == upmix_lang.SOUND_PROC_TEXTS["uk"]
assert ua_tone[1010:1055] == upmix_lang.SOUND_PROC_TEXTS["uk"]
assert uk_tone[1006] == upmix_lang.SURROUND_EXTRAS["uk"][0]
assert "General" not in uk_tone[1007], uk_tone[1007]

uk_cm = strings(z, "resources/HMIConnectivityEvoHigh/strings_uk_UA.data")[0]
ua_cm = strings(z, "resources/HMIConnectivityEvoHigh/strings_ua_UA.data")[0]
assert uk_cm[1500:1609] == upmix_lang.cm_texts("uk_UA")
assert ua_cm[1500:1609] == upmix_lang.cm_texts("uk_UA")

xx = strings(z, "resources/HMIToneEvoHigh/strings_xx_XX.data")[0]
assert xx[1000:1009] == ["CarPlay UpMix", "Off"] + upmix_lang.LEVELS["en"] + upmix_lang.SURROUND_EXTRAS["en"] + ["CarPlay settings"]
assert xx[1010:1055] == upmix_lang.SOUND_PROC_TEXTS["en"]

cm_ru = strings(z, "resources/HMIConnectivityEvoHigh/strings_ru_RU.data")[0]
assert cm_ru[1500:1609] == upmix_lang.cm_texts("ru_RU"), cm_ru[1500:1609]
assert len(cm_ru) == 1609
assert len(upmix_lang.cm_texts("en_US")) == 109

for loc, vals in upmix_lang.CM_TEXTS.items():
    assert len(vals) == 25, (loc, len(vals))
for loc, vals in upmix_lang.CM_TEXTS_EXTRA.items():
    assert len(vals) == 84, (loc, len(vals))
for loc, vals in upmix_lang.SOUND_PROC_TEXTS.items():
    assert len(vals) == 45, (loc, len(vals))
# every language is translated in full: no row falls back to English beside translated ones (#126)
assert set(upmix_lang.CM_TEXTS) == set(upmix_lang.CM_TEXTS_EXTRA) == set(upmix_lang.SOUND_PROC_TEXTS)
assert set(upmix_lang.LEVELS) == set(upmix_lang.CM_TEXTS) == set(upmix_lang.SURROUND_EXTRAS)
for loc in upmix_lang.CM_TEXTS:
    full = upmix_lang.cm_texts(loc)
    assert all(full) and len(full) == 109, loc
    # the two key hints name the language's own Off choice
    assert full[4] + " = " in full[30] and full[4] + " = " in full[54], (loc, full[4], full[30])
    sp = upmix_lang.SOUND_PROC_TEXTS[loc]
    assert all(sp) and len(sp) == 45, loc
    if loc != "en":
        same = [t for t, e in zip(full, upmix_lang.cm_texts("en"))
                if t == e and len(t) > 12 and " " in t
                and t not in ("Spatial Audio", "USB CarPlay", "Standard (1440x542)", "Medium (1792x672)", "Compact (1920x720)")]
        assert not same, (loc, same)
        same_sp = [t for t, e in zip(sp, upmix_lang.SOUND_PROC_TEXTS["en"])
                   if t == e and len(t) > 10 and " " in t
                   and t not in ("CarPlay 2.0", "CarPlay 5.1", "CarPlay 5.1.2")]
        assert not same_sp, (loc, same_sp)

assert upmix_lang.cm_texts("zh_CN")[25] != upmix_lang.cm_texts("en")[25] and upmix_lang.cm_texts("zh_HK") != upmix_lang.cm_texts("zh_CN")
assert upmix_lang.cm_texts("ja_JP")[38] != "Controls" and upmix_lang.cm_texts("ko_KR") == upmix_lang.cm_texts("en")

# Verify English texts match Java FALLBACK_TEXTS slot-for-slot (no menu label drift)
def extract_java_fallback(rel_path):
    src = open(os.path.join(here, "..", rel_path), "r", encoding="utf-8").read()
    m = re.search(r"FALLBACK_TEXTS\s*=\s*new String\[\]\{(.*?)\};", src, re.S)
    assert m, f"FALLBACK_TEXTS not found in {rel_path}"
    return re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1))

assert upmix_lang.cm_texts("en_US") == extract_java_fallback(
    "java_patch/com/luka/carplay/connectivity/CarPlaySettingsUi.java")
assert upmix_lang.SOUND_PROC_TEXTS["en"] == extract_java_fallback(
    "java_patch/com/luka/carplay/tone/SoundProcessingMenu.java")

# Audit: SoundProcessingMenu must never copy stock Audi THREE_D_MODE_CHOICE textIds (e.g. Ukrainian "Слабко")
spm_src = open(os.path.join(here, "..", "java_patch/com/luka/carplay/tone/SoundProcessingMenu.java"), "r", encoding="utf-8").read()
assert "refCombo.getTextIds()" not in spm_src, "SoundProcessingMenu must use our own localized text IDs, never stock refCombo.getTextIds()"

# Audit: zero namespace-1009 persistence key collisions across CarPlaySettingsUi, SoundProcessingProfiles, CarPlayAudioFocusPolicy
def extract_ns1009_keys(rel_path):
    src = open(os.path.join(here, "..", rel_path), "r", encoding="utf-8").read()
    found = {}
    for name, val in re.findall(r"\b(KEY_[A-Z0-9_]+)\s*=\s*(10\d\d)\s*;", src):
        v = int(val)
        assert v not in found, f"Duplicate ns1009 key {v} in {rel_path}: {found[v]} vs {name}"
        found[v] = name
    return found

keys_cm = extract_ns1009_keys("java_patch/com/luka/carplay/connectivity/CarPlaySettingsUi.java")
keys_sp = extract_ns1009_keys("java_patch/com/luka/carplay/tone/SoundProcessingProfiles.java")
keys_af = extract_ns1009_keys("java_patch/com/luka/carplay/core/CarPlayAudioFocusPolicy.java")
assert (set(keys_cm) & set(keys_sp)) <= {1008}, f"ns1009 collision CM vs SP: {set(keys_cm) & set(keys_sp)}"
assert not (set(keys_cm) & set(keys_af)), f"ns1009 collision CM vs AF: {set(keys_cm) & set(keys_af)}"
assert not (set(keys_sp) & set(keys_af)), f"ns1009 collision SP vs AF: {set(keys_sp) & set(keys_af)}"

assert raw["resources/HMICarEvoHigh/strings_ru_RU.data"] == car_before
once = open(z, "rb").read()
assert upmix_lang.patch(z) == 0 and open(z, "rb").read() == once            # idempotent

# upgrade from older 25-slot..104-slot Connectivity installs extends cleanly to 109 slots
for old_end in (1525, 1567, 1579, 1583, 1585, 1589, 1591, 1596, 1598, 1602, 1604):
    names, meta, raw = ldzip.zip_read(once)
    ck = "resources/HMIConnectivityEvoHigh/strings_ru_RU.data"
    cs, cfl = ldzip.d_unpack(raw[ck]); body = ldzip.d_pack(cs[:old_end], cfl[:old_end])
    raw[ck] = body; meta[ck] = (0, ldzip.crc32(body), len(body))
    open(z, "wb").write(ldzip.zip_write(names, meta, raw))
    assert upmix_lang.patch(z) == 0 and open(z, "rb").read() == once

# upgrade from the retired 109-slot build (with manual Touchpad Type at 1604..1608): the
# Navigation Prompt Mixing rows added at 1604..1608 replace the retired ones (ours, not
# another mod's) and the table stays at 109
names, meta, raw = ldzip.zip_read(once)
ck = "resources/HMIConnectivityEvoHigh/strings_ru_RU.data"
cs, cfl = ldzip.d_unpack(raw[ck])
retired_ru = ["\u0422\u0438\u043f \u0442\u0430\u0447\u043f\u0430\u0434\u0430", "\u0410\u0432\u0442\u043e",
              "Round (A4/A5)", "Rectangular (Q5/Q7)", "Calibrate cursor scaling for round or rectangular touchpad"]
assert all(t in upmix_lang.CM_RETIRED_TEXTS for t in retired_ru)
body = ldzip.d_pack(cs[:1604] + retired_ru, bytearray(cfl[:1604]) + bytearray([8, 8, 8, 8, 8]))
raw[ck] = body; meta[ck] = (0, ldzip.crc32(body), len(body))
open(z, "wb").write(ldzip.zip_write(names, meta, raw))
assert upmix_lang.patch(z) == 0 and open(z, "rb").read() == once

# MicroPython compatibility guard: pure ASCII and no bytearray subscript deletion (del x[...])
for _script in ("upmix_lang.py", "ldzip.py"):
    _src = open(os.path.join(here, "..", "deploy", "lang", _script), "r", encoding="utf-8").read()
    _src.encode("ascii")
    _tree = ast.parse(_src)
    for _node in ast.walk(_tree):
        if isinstance(_node, ast.Delete):
            for _tgt in _node.targets:
                assert not isinstance(_tgt, ast.Subscript), f"MicroPython forbids del subscript in {_script}:{_node.lineno}"

# an older 49-slot Connectivity install grows to 79 slots; its old texts are replaced
names, meta, raw = ldzip.zip_read(once)
ck = "resources/HMIConnectivityEvoHigh/strings_ru_RU.data"
cs, cfl = ldzip.d_unpack(raw[ck])
old_cs = cs[:1529] + ["Console Keys Open CarPlay"] + cs[1530:1549]
body = ldzip.d_pack(old_cs, bytearray(cfl[:1549]))
raw[ck] = body; meta[ck] = (0, ldzip.crc32(body), len(body))
open(z, "wb").write(ldzip.zip_write(names, meta, raw))
assert upmix_lang.patch(z) == 0 and open(z, "rb").read() == once

# upgrade from older 8-slot, 9-slot, and 41-slot Tone installs extends cleanly to 55 slots (1000..1054)
for old_end in (1008, 1009, 1041, 1053):
    names, meta, raw = ldzip.zip_read(once)
    k = "resources/HMIToneEvoHigh/strings_ru_RU.data"
    s, fl = ldzip.d_unpack(raw[k]); body = ldzip.d_pack(s[:old_end], fl[:old_end])
    raw[k] = body; meta[k] = (0, ldzip.crc32(body), len(body))
    open(z, "wb").write(ldzip.zip_write(names, meta, raw))
    assert upmix_lang.patch(z) == 0 and open(z, "rb").read() == once

# upgrade from older 53-slot Tone install with outdated hint wording in 1011..1052:
# slot 1010 holds our localized "General" anchor, so in-place update succeeds
names, meta, raw = ldzip.zip_read(once)
k = "resources/HMIToneEvoHigh/strings_ru_RU.data"
s, fl = ldzip.d_unpack(raw[k])
old_s = list(s)
old_s[1011] = "Old SoundProcessingMenu wording"
old_s[1020] = "Old Surround label"
body = ldzip.d_pack(old_s, fl)
raw[k] = body; meta[k] = (0, ldzip.crc32(body), len(body))
open(z, "wb").write(ldzip.zip_write(names, meta, raw))
assert upmix_lang.patch(z) == 0 and open(z, "rb").read() == once

# older install with another mod's text in slot 1008 or slot 1010 (or 1011 with empty 1010): not overwritten
for bad_slot in (1008, 1010, 1053, 1054):
    names, meta, raw = ldzip.zip_read(once)
    k = "resources/HMIToneEvoHigh/strings_ru_RU.data"
    s, fl = ldzip.d_unpack(raw[k])
    s2 = list(s[:bad_slot]) + ["Other mod"]
    fl2 = bytearray(fl[:bad_slot]) + bytearray([8])
    body = ldzip.d_pack(s2, fl2)
    raw[k] = body; meta[k] = (0, ldzip.crc32(body), len(body))
    open(z, "wb").write(ldzip.zip_write(names, meta, raw))
    assert upmix_lang.patch(z) == 1 and strings(z, k)[0][bad_slot] == "Other mod"

names, meta, raw = ldzip.zip_read(once)
k = "resources/HMIToneEvoHigh/strings_ru_RU.data"
s, fl = ldzip.d_unpack(raw[k])
s2 = list(s[:1010]) + ["", "Other mod"]
fl2 = bytearray(fl[:1010]) + bytearray([0, 8])
body = ldzip.d_pack(s2, fl2)
raw[k] = body; meta[k] = (0, ldzip.crc32(body), len(body))
open(z, "wb").write(ldzip.zip_write(names, meta, raw))
assert upmix_lang.patch(z) == 1 and strings(z, k)[0][1011] == "Other mod"

# someone else's text in Connectivity slots 1596..1603 after a recognized block: never overwritten
for base_slot, bad_tail in (
    (1596, ["Other mod"]),
    (1596, ["", "Other mod"]),
    (1596, ["Other A", "Other B"]),
    (1598, ["Other mod"]),
    (1598, ["Wired Phone Reminder Only"]),
    (1598, ["", "", "", "Other mod"]),
    (1602, ["Other mod"]),
    (1602, ["", "Other mod"]),
):
    names, meta, raw = ldzip.zip_read(once)
    ck = "resources/HMIConnectivityEvoHigh/strings_ru_RU.data"
    cs, cfl = ldzip.d_unpack(raw[ck])
    cs2 = list(cs[:base_slot]) + bad_tail
    cfl2 = bytearray(cfl[:base_slot]) + bytearray([8 if x else 0 for x in bad_tail])
    body = ldzip.d_pack(cs2, cfl2)
    raw[ck] = body; meta[ck] = (0, ldzip.crc32(body), len(body))
    open(z, "wb").write(ldzip.zip_write(names, meta, raw))
    assert upmix_lang.patch(z) == 1 and strings(z, ck)[0][base_slot:base_slot + len(bad_tail)] == bad_tail

# the added-slot guard accepts our own full block in every language (re-running is idempotent
# with more than eight added slots), and someone else's text in 1604..1608 is still refused
for loc in upmix_lang.CM_TEXTS:
    assert upmix_lang._cm_added_foreign(upmix_lang.cm_texts(loc)) == [], loc
for base_slot, bad_tail in (
    (1604, ["Other mod"]),
    (1606, ["Other mod"]),
    (1608, ["Other mod"]),
    (1604, ["Navigation Prompt Mixing", "Gentle"]),   # ours, but in the wrong slot
    (1609, ["Other mod"]),
):
    names, meta, raw = ldzip.zip_read(once)
    ck = "resources/HMIConnectivityEvoHigh/strings_ru_RU.data"
    cs, cfl = ldzip.d_unpack(raw[ck])
    cs2 = list(cs[:base_slot]) + bad_tail
    cfl2 = bytearray(cfl[:base_slot]) + bytearray([8 if x else 0 for x in bad_tail])
    body = ldzip.d_pack(cs2, cfl2)
    raw[ck] = body; meta[ck] = (0, ldzip.crc32(body), len(body))
    open(z, "wb").write(ldzip.zip_write(names, meta, raw))
    if base_slot == 1609:
        # past our block: not ours to judge, the patch leaves the tail alone
        assert upmix_lang.patch(z) == 0 and strings(z, ck)[0][1609] == "Other mod"
    else:
        assert upmix_lang.patch(z) == 1 and strings(z, ck)[0][base_slot:base_slot + len(bad_tail)] == bad_tail

# someone else's text in slot 1000: that locale is skipped, the run reports it
names, meta, raw = ldzip.zip_read(once)
k = "resources/HMIToneEvoHigh/strings_xx_XX.data"
s, fl = ldzip.d_unpack(raw[k]); s[1000] = "Other mod"; body = ldzip.d_pack(s, fl)
raw[k] = body; meta[k] = (0, ldzip.crc32(body), len(body))
open(z, "wb").write(ldzip.zip_write(names, meta, raw))
assert upmix_lang.patch(z) == 1 and strings(z, k)[0][1000] == "Other mod"

# Optional Infoline pixel-width guard when AudiTypeDisplayHigh font + Pillow are present
_audi_font_path = "/mnt/shared/AUDI_2/Tools/kzb-repalyer/runtime/fonts/AudiTypeDisplayHigh-Normal_13.ttf"
if os.path.exists(_audi_font_path):
    try:
        from PIL import ImageFont
    except ImportError:
        ImageFont = None
    if ImageFont is not None:
        _af = ImageFont.truetype(_audi_font_path, 23)
        _cm_1line = [2, 7, 9, 14, 16, 20, 24, 26, 28, 30, 34, 46, 48, 54, 64, 66, 67, 68, 70, 71, 72, 74, 76, 77, 78, 82, 88, 95, 97, 99, 101, 102, 108]
        _sp_1line = [1, 3, 5, 7, 9, 11, 12, 14, 16, 17, 19, 21, 29, 30, 32, 34, 36, 37, 42]
        for _loc in upmix_lang.CM_TEXTS:
            if _loc in ("ar", "ja", "zh", "zh_HK"):
                continue
            _cm = upmix_lang.cm_texts(_loc)
            for _i in _cm_1line:
                _w = _af.getlength(_cm[_i])
                assert _w <= 755.0, f"CM[{_i}] {_loc} exceeds 1-line safe width ({_w:.1f}px > 755px): {_cm[_i]}"
            # CM[40] is a deliberate 2-line hint; ensure it never risks 3 lines (safe 755px per line)
            _words = _cm[40].split(" ")
            _lines, _cur = [], ""
            for _wd in _words:
                _cand = (_cur + " " + _wd) if _cur else _wd
                if _cur and _af.getlength(_cand) > 755.0:
                    _lines.append(_cur); _cur = _wd
                else:
                    _cur = _cand
            if _cur:
                _lines.append(_cur)
            assert len(_lines) <= 2, f"CM[40] {_loc} wraps past 2 lines: {_lines}"
            if len(_lines) == 2:
                assert _af.getlength(_lines[1]) <= 650.0, f"CM[40] {_loc} L2 too close to overflow: {_lines[1]}"
            _surr_w = _af.getlength(upmix_lang.SURROUND_EXTRAS[_loc][1])
            assert _surr_w <= 545.0, f"SURROUND_EXTRAS[1] {_loc} exceeds 1-line safe width ({_surr_w:.1f}px > 545px)"
            _sp = upmix_lang.SOUND_PROC_TEXTS[_loc]
            for _i in _sp_1line:
                _w = _af.getlength(_sp[_i])
                assert _w <= 545.0, f"SP[{_i}] {_loc} exceeds 1-line safe width ({_w:.1f}px > 545px): {_sp[_i]}"

print("upmix_lang_test: Tone 1000..1054, Connectivity 1500..1608, uk/ua alias, 25 langs, upgrades, foreign-slot protection PASS")
