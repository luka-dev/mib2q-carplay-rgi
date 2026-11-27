# upmix_lang_test.py - deploy/lang/upmix_lang.py on a synthetic lang_data.zip:
# slots 1000..1008 in every Sound locale, slots 1500..1507 in every Connectivity
# locale, Off from slot 303, English for an unknown locale, other entries
# byte-identical, idempotent, someone else's text in the slots never overwritten.
# python3 tests/upmix_lang_test.py
import os, sys, tempfile
here = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(here, "..", "deploy", "lang"))
import ldzip, upmix_lang

def table(off):
    strs = ["s%d" % i for i in range(897)]
    strs[303] = off
    return ldzip.d_pack(strs, bytearray(897))

def build(path, extra=None):
    names, meta, raw = [], {}, {}
    for name, body in [("resources/HMIToneEvoHigh/strings_ru_RU.data", table("vykl")),
                       ("resources/HMIToneEvoHigh/strings_xx_XX.data", table("Off")),
                       ("resources/HMIConnectivityEvoHigh/strings_ru_RU.data", table("cm_ru")),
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
assert len(ru) == 1009
assert ru[897:1000] == [""] * 103 and ru[:897] == strings(z, "resources/HMIToneEvoHigh/strings_ru_RU.data")[0][:897]
xx = strings(z, "resources/HMIToneEvoHigh/strings_xx_XX.data")[0]
assert xx[1000:1009] == ["CarPlay UpMix", "Off"] + upmix_lang.LEVELS["en"] + upmix_lang.SURROUND_EXTRAS["en"] + ["CarPlay settings"]
cm_ru = strings(z, "resources/HMIConnectivityEvoHigh/strings_ru_RU.data")[0]
assert cm_ru[1500:1539] == upmix_lang.cm_texts("ru_RU"), cm_ru[1500:1539]
assert len(cm_ru) == 1539
assert len(upmix_lang.cm_texts("en_US")) == 39
for loc, vals in upmix_lang.CM_TEXTS.items():
    assert len(vals) == 25, (loc, len(vals))
for loc, vals in upmix_lang.CM_TEXTS_EXTRA.items():
    assert len(vals) == 14, (loc, len(vals))
# Verify English texts match CarPlaySettingsUi.FALLBACK_TEXTS slot-for-slot (no menu label drift)
import re
ui_src = open(os.path.join(here, "..", "java_patch", "com", "luka", "carplay", "connectivity", "CarPlaySettingsUi.java"), "r", encoding="utf-8").read()
m = re.search(r"FALLBACK_TEXTS\s*=\s*new String\[\]\{(.*?)\};", ui_src, re.S)
assert m, "FALLBACK_TEXTS not found in CarPlaySettingsUi.java"
java_texts = re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1))
assert upmix_lang.cm_texts("en_US") == java_texts, (upmix_lang.cm_texts("en_US"), java_texts)
assert raw["resources/HMICarEvoHigh/strings_ru_RU.data"] == car_before
once = open(z, "rb").read()
assert upmix_lang.patch(z) == 0 and open(z, "rb").read() == once            # idempotent
# upgrade from older 25-slot Connectivity install extends cleanly to 39 slots
names, meta, raw = ldzip.zip_read(once)
ck = "resources/HMIConnectivityEvoHigh/strings_ru_RU.data"
cs, cfl = ldzip.d_unpack(raw[ck]); body = ldzip.d_pack(cs[:1525], cfl[:1525])
raw[ck] = body; meta[ck] = (0, ldzip.crc32(body), len(body))
open(z, "wb").write(ldzip.zip_write(names, meta, raw))
assert upmix_lang.patch(z) == 0 and open(z, "rb").read() == once
# MicroPython compatibility guard: bytearray does not support item/slice deletion (del x[...])
import ast
for _script in ("upmix_lang.py", "ldzip.py"):
    _tree = ast.parse(open(os.path.join(here, "..", "deploy", "lang", _script), "r", encoding="utf-8").read())
    for _node in ast.walk(_tree):
        if isinstance(_node, ast.Delete):
            for _tgt in _node.targets:
                assert not isinstance(_tgt, ast.Subscript), f"MicroPython forbids del subscript in {_script}:{_node.lineno}"
# upgrade from older 45-slot Connectivity install (with stale Cursor Snapping / Auto-Connect / BT Guard) trims cleanly to 39 slots
names, meta, raw = ldzip.zip_read(once)
cs, cfl = ldzip.d_unpack(raw[ck])
stale_cs = cs[:1525] + ["Cursor Snapping", "hint"] + cs[1525:1539] + ["stale1", "stale2", "stale3", "stale4"]
stale_cfl = bytearray(cfl[:1525]) + bytearray([8] * 20)
body = ldzip.d_pack(stale_cs, stale_cfl)
raw[ck] = body; meta[ck] = (0, ldzip.crc32(body), len(body))
open(z, "wb").write(ldzip.zip_write(names, meta, raw))
assert upmix_lang.patch(z) == 0 and open(z, "rb").read() == once
# an install from before slot 1008 existed (eight texts): the ninth is added, the rest kept
names, meta, raw = ldzip.zip_read(once)
k = "resources/HMIToneEvoHigh/strings_ru_RU.data"
s, fl = ldzip.d_unpack(raw[k]); body = ldzip.d_pack(s[:1008], fl[:1008])
raw[k] = body; meta[k] = (0, ldzip.crc32(body), len(body))
open(z, "wb").write(ldzip.zip_write(names, meta, raw))
assert upmix_lang.patch(z) == 0 and open(z, "rb").read() == once
# the same older install with another mod's text in the slot we now add: not overwritten
s2 = s[:1008] + ["Other mod"]; body = ldzip.d_pack(s2, bytearray(fl[:1008]) + bytearray([8]))
raw[k] = body; meta[k] = (0, ldzip.crc32(body), len(body))
open(z, "wb").write(ldzip.zip_write(names, meta, raw))
assert upmix_lang.patch(z) == 1 and strings(z, k)[0][1008] == "Other mod"
# someone else's text in a slot: that locale is skipped, the run reports it
names, meta, raw = ldzip.zip_read(once)
k = "resources/HMIToneEvoHigh/strings_xx_XX.data"
s, fl = ldzip.d_unpack(raw[k]); s[1000] = "Other mod"; body = ldzip.d_pack(s, fl)
raw[k] = body; meta[k] = (0, ldzip.crc32(body), len(body))
open(z, "wb").write(ldzip.zip_write(names, meta, raw))
assert upmix_lang.patch(z) == 1 and strings(z, k)[0][1000] == "Other mod"
print("upmix_lang_test: slots 1000..1008, stock Off, upgrade from eight texts, English fallback, other screens untouched, idempotent, foreign slots kept PASS")
