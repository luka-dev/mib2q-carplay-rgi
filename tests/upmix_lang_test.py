# upmix_lang_test.py - deploy/lang/upmix_lang.py on a synthetic lang_data.zip:
# slots 1000..1052 in every Sound locale (incl. SoundProcessingMenu 1010..1052),
# slots 1500..1598 in every Connectivity locale (including the vehicle card),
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
assert ru[1010:1053] == upmix_lang.SOUND_PROC_TEXTS["ru"], ru[1010:1053]
assert len(ru) == 1053
assert ru[897:1000] == [""] * 103 and ru[:897] == strings(z, "resources/HMIToneEvoHigh/strings_ru_RU.data")[0][:897]

# uk_UA and ua_UA both resolve to Ukrainian across Tone and Connectivity
uk_tone = strings(z, "resources/HMIToneEvoHigh/strings_uk_UA.data")[0]
ua_tone = strings(z, "resources/HMIToneEvoHigh/strings_ua_UA.data")[0]
assert uk_tone[1010:1053] == upmix_lang.SOUND_PROC_TEXTS["uk"]
assert ua_tone[1010:1053] == upmix_lang.SOUND_PROC_TEXTS["uk"]
assert uk_tone[1006] == upmix_lang.SURROUND_EXTRAS["uk"][0]
assert "General" not in uk_tone[1007], uk_tone[1007]

uk_cm = strings(z, "resources/HMIConnectivityEvoHigh/strings_uk_UA.data")[0]
ua_cm = strings(z, "resources/HMIConnectivityEvoHigh/strings_ua_UA.data")[0]
assert uk_cm[1500:] == upmix_lang.cm_texts("uk_UA")
assert ua_cm[1500:] == upmix_lang.cm_texts("uk_UA")

xx = strings(z, "resources/HMIToneEvoHigh/strings_xx_XX.data")[0]
assert xx[1000:1009] == ["CarPlay UpMix", "Off"] + upmix_lang.LEVELS["en"] + upmix_lang.SURROUND_EXTRAS["en"] + ["CarPlay settings"]
assert xx[1010:1053] == upmix_lang.SOUND_PROC_TEXTS["en"]

cm_ru = strings(z, "resources/HMIConnectivityEvoHigh/strings_ru_RU.data")[0]
assert cm_ru[1500:] == upmix_lang.cm_texts("ru_RU"), cm_ru[1500:]
assert len(cm_ru) == 1599
assert len(upmix_lang.cm_texts("en_US")) == 99

for loc, vals in upmix_lang.CM_TEXTS.items():
    assert len(vals) == 25, (loc, len(vals))
for loc, vals in upmix_lang.CM_TEXTS_EXTRA.items():
    assert len(vals) == 58, (loc, len(vals))
for loc, vals in upmix_lang.SOUND_PROC_TEXTS.items():
    assert len(vals) == 43, (loc, len(vals))
# every language is translated in full: no row falls back to English beside translated ones (#126)
assert set(upmix_lang.CM_TEXTS) == set(upmix_lang.CM_TEXTS_EXTRA) == set(upmix_lang.SOUND_PROC_TEXTS)
assert set(upmix_lang.CM_TEXTS) == set(upmix_lang.CM_VEHICLE_CARD_TEXTS)
assert set(upmix_lang.CM_TEXTS) == set(upmix_lang.CM_VEHICLE_EXTRA_TEXTS)
assert set(upmix_lang.CM_TEXTS) == set(upmix_lang.CM_CARD_LEGACY_TEXTS)
assert set(upmix_lang.LEVELS) == set(upmix_lang.CM_TEXTS) == set(upmix_lang.SURROUND_EXTRAS)
for loc in upmix_lang.CM_TEXTS:
    full = upmix_lang.cm_texts(loc)
    assert all(full) and len(full) == 99, loc
    # the two key hints name the language's own Off choice
    assert full[4] + " = " in full[30] and full[4] + " = " in full[54], (loc, full[4], full[30])
    sp = upmix_lang.SOUND_PROC_TEXTS[loc]
    assert all(sp) and len(sp) == 43, loc
    if loc != "en":
        same = [t for t, e in zip(full, upmix_lang.cm_texts("en"))
                if t == e and len(t) > 12 and " " in t and t not in ("Spatial Audio", "USB CarPlay")]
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

# Older Connectivity installs extend cleanly, including the previous vehicle card menu.
for old_end in (1525, 1567, 1579, 1597, 1598, 1599):
    names, meta, raw = ldzip.zip_read(once)
    ck = "resources/HMIConnectivityEvoHigh/strings_ru_RU.data"
    cs, cfl = ldzip.d_unpack(raw[ck])
    if old_end == 1597:
        for slot, legacy in zip(upmix_lang.CM_CARD_LEGACY_SLOTS, upmix_lang.CM_CARD_LEGACY_TEXTS["ru"]):
            cs[slot] = legacy
    body = ldzip.d_pack(cs[:old_end], cfl[:old_end])
    raw[ck] = body; meta[ck] = (0, ldzip.crc32(body), len(body))
    open(z, "wb").write(ldzip.zip_write(names, meta, raw))
    assert upmix_lang.patch(z) == 0 and open(z, "rb").read() == once

# An existing CarPlay menu or vehicle card does not own foreign text in the card block.
for slot in range(1583, 1599):
    names, meta, raw = ldzip.zip_read(once)
    cs, cfl = ldzip.d_unpack(raw[ck])
    cs[slot] = "Other mod"
    if slot == 1583:
        cs, cfl = cs[:1584], cfl[:1584]  # older CarPlay menu with no vehicle card
    body = ldzip.d_pack(cs, cfl)
    raw[ck] = body; meta[ck] = (0, ldzip.crc32(body), len(body))
    conflict = ldzip.zip_write(names, meta, raw)
    open(z, "wb").write(conflict)
    assert upmix_lang.patch(z) == 1 and open(z, "rb").read() == conflict, slot

# A known label in the wrong slot remains foreign even when our card title is present.
names, meta, raw = ldzip.zip_read(once)
cs, cfl = ldzip.d_unpack(raw[ck])
cs[1598] = cs[1597]
body = ldzip.d_pack(cs, cfl)
raw[ck] = body; meta[ck] = (0, ldzip.crc32(body), len(body))
conflict = ldzip.zip_write(names, meta, raw)
open(z, "wb").write(conflict)
assert upmix_lang.patch(z) == 1 and open(z, "rb").read() == conflict

# Leave the retired last slot intact on upgrade, regardless of who wrote it.
for retired_text in ("Current Consumption", "Other mod"):
    names, meta, raw = ldzip.zip_read(once)
    cs, cfl = ldzip.d_unpack(raw[ck])
    cs[1585] = upmix_lang.CM_CARD_LEGACY_TEXTS["ru"][1]
    body = ldzip.d_pack(cs + [retired_text], cfl + [8])
    raw[ck] = body; meta[ck] = (0, ldzip.crc32(body), len(body))
    open(z, "wb").write(ldzip.zip_write(names, meta, raw))
    assert upmix_lang.patch(z) == 0
    assert strings(z, ck)[0][1500:] == upmix_lang.cm_texts("ru_RU") + [retired_text]

# MicroPython compatibility guard: bytearray does not support item/slice deletion (del x[...])
for _script in ("upmix_lang.py", "ldzip.py"):
    _encoding = "ascii" if _script == "upmix_lang.py" else "utf-8"
    with open(os.path.join(here, "..", "deploy", "lang", _script), encoding=_encoding) as _source:
        _tree = ast.parse(_source.read())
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

# upgrade from older 8-slot, 9-slot, and 41-slot Tone installs extends cleanly to 53 slots (1000..1052)
for old_end in (1008, 1009, 1041):
    names, meta, raw = ldzip.zip_read(once)
    k = "resources/HMIToneEvoHigh/strings_ru_RU.data"
    s, fl = ldzip.d_unpack(raw[k]); body = ldzip.d_pack(s[:old_end], fl[:old_end])
    raw[k] = body; meta[k] = (0, ldzip.crc32(body), len(body))
    open(z, "wb").write(ldzip.zip_write(names, meta, raw))
    assert upmix_lang.patch(z) == 0 and open(z, "rb").read() == once

# older install with another mod's text in slot 1008 or slot 1010: not overwritten
for bad_slot in (1008, 1010):
    names, meta, raw = ldzip.zip_read(once)
    k = "resources/HMIToneEvoHigh/strings_ru_RU.data"
    s, fl = ldzip.d_unpack(raw[k])
    s2 = list(s[:bad_slot]) + ["Other mod"]
    fl2 = bytearray(fl[:bad_slot]) + bytearray([8])
    body = ldzip.d_pack(s2, fl2)
    raw[k] = body; meta[k] = (0, ldzip.crc32(body), len(body))
    open(z, "wb").write(ldzip.zip_write(names, meta, raw))
    assert upmix_lang.patch(z) == 1 and strings(z, k)[0][bad_slot] == "Other mod"

# someone else's text in slot 1000: that locale is skipped, the run reports it
names, meta, raw = ldzip.zip_read(once)
k = "resources/HMIToneEvoHigh/strings_xx_XX.data"
s, fl = ldzip.d_unpack(raw[k]); s[1000] = "Other mod"; body = ldzip.d_pack(s, fl)
raw[k] = body; meta[k] = (0, ldzip.crc32(body), len(body))
open(z, "wb").write(ldzip.zip_write(names, meta, raw))
assert upmix_lang.patch(z) == 1 and strings(z, k)[0][1000] == "Other mod"

print("upmix_lang_test: Tone 1000..1052, Connectivity 1500..1598, uk/ua alias, 25 langs, upgrades, foreign-slot protection PASS")
