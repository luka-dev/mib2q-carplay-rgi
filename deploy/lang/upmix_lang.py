# upmix_lang.py - add the Sound effects ("Surround") and Connection manager
# ("CarPlay settings" -> "Spatial Audio" / "UpMix" + Infoline hints) texts to lang_data.zip.
# Runs on micropython (M.I.B. apps/sbin/beta) or python3; called by the
# installer (mod/custom.sh, patch_lang) with the zip path:
#
#   micropython upmix_lang.py /mnt/app/eso/hmi/lsd/jars/lang_data.zip
#
# Copyright (c) 2026 LuKa (@LuKa_dev)
import sys, os, struct
here = sys.argv[0].rsplit("/", 1)[0] if "/" in sys.argv[0] else "."
sys.path.append(here)
import ldzip

SCREEN = "HMIToneEvoHigh"
CM_SCREEN = "HMIConnectivityEvoHigh"
LABEL = "CarPlay UpMix"
OUR_LABELS = (LABEL, "UpMix")   # any wording we ever wrote: rewritten, not "taken"
SLOT = 1000          # past the stock Tone table (897 slots on US/EU/CN); text id = 1000000 + slot
CM_SLOT = 1500       # past the stock Connectivity table (~1228 slots); text id = 2500000 + slot

LEVELS = {
    "en": ["Moderate", "Normal", "Full", "Aggressive"],
    "ar": ["\u0645\u0639\u062a\u062f\u0644", "\u0639\u0627\u062f\u064a", "\u0643\u0627\u0645\u0644", "\u0645\u0643\u062b\u0641"],
    "cs": ["M\u00edrn\u00fd", "Norm\u00e1ln\u00ed", "Pln\u00fd", "Agresivn\u00ed"],
    "da": ["Moderat", "Normal", "Fuld", "Aggressiv"],
    "de": ["Moderat", "Normal", "Voll", "Aggressiv"],
    "el": ["\u039c\u03ad\u03c4\u03c1\u03b9\u03bf", "\u039a\u03b1\u03bd\u03bf\u03bd\u03b9\u03ba\u03cc", "\u03a0\u03bb\u03ae\u03c1\u03b5\u03c2", "\u0395\u03c0\u03b9\u03b8\u03b5\u03c4\u03b9\u03ba\u03cc"],
    "es": ["Moderado", "Normal", "Completo", "Agresivo"],
    "fi": ["Maltillinen", "Normaali", "T\u00e4ysi", "Aggressiivinen"],
    "fr": ["Mod\u00e9r\u00e9", "Normal", "Complet", "Agressif"],
    "hu": ["M\u00e9rs\u00e9kelt", "Norm\u00e1l", "Teljes", "Agressz\u00edv"],
    "it": ["Moderato", "Normale", "Pieno", "Aggressivo"],
    "ms": ["Sederhana", "Biasa", "Penuh", "Agresif"],
    "nb": ["Moderat", "Normal", "Full", "Aggressiv"],
    "nl": ["Gematigd", "Normaal", "Volledig", "Agressief"],
    "pl": ["Umiarkowany", "Normalny", "Pe\u0142ny", "Agresywny"],
    "pt": ["Moderado", "Normal", "Completo", "Agressivo"],
    "ro": ["Moderat", "Normal", "Complet", "Agresiv"],
    "ru": ["\u0423\u043c\u0435\u0440\u0435\u043d\u043d\u044b\u0439", "\u041e\u0431\u044b\u0447\u043d\u044b\u0439", "\u041f\u043e\u043b\u043d\u044b\u0439", "\u0410\u0433\u0440\u0435\u0441\u0441\u0438\u0432\u043d\u044b\u0439"],
    "sl": ["Zmerno", "Normalno", "Polno", "Agresivno"],
    "sv": ["M\u00e5ttlig", "Normal", "Full", "Aggressiv"],
    "tr": ["Orta", "Normal", "Tam", "Agresif"],
    "uk": ["\u041f\u043e\u043c\u0456\u0440\u043d\u0438\u0439", "\u0417\u0432\u0438\u0447\u0430\u0439\u043d\u0438\u0439", "\u041f\u043e\u0432\u043d\u0438\u0439", "\u0410\u0433\u0440\u0435\u0441\u0438\u0432\u043d\u0438\u0439"],
    "zh": ["\u9002\u4e2d", "\u6807\u51c6", "\u5b8c\u6574", "\u5f3a\u70c8"],
    "zh_HK": ["\u9069\u4e2d", "\u6a19\u6e96", "\u5b8c\u6574", "\u5f37\u70c8"],
}
OFF_SLOT = 303

SURROUND_EXTRAS = {
    "en": ["Sound processing", "Turn off to bypass Surround and 3D processing for direct linear audio"],
    "de": ["Klangverarbeitung", "Ausschalten, um Surround- und 3D-Verarbeitung f\u00fcr direkten Linear-Ton zu umgehen"],
    "ru": ["\u041e\u0431\u0440\u0430\u0431\u043e\u0442\u043a\u0430 \u0437\u0432\u0443\u043a\u0430", "\u0412\u044b\u043a\u043b\u044e\u0447\u0438\u0442\u0435 \u0434\u043b\u044f \u043f\u0440\u044f\u043c\u043e\u0439 \u043f\u0435\u0440\u0435\u0434\u0430\u0447\u0438 \u0437\u0432\u0443\u043a\u0430 \u0432 \u043e\u0431\u0445\u043e\u0434 \u043e\u0431\u0440\u0430\u0431\u043e\u0442\u043a\u0438 Surround \u0438 3D"],
    "uk": ["\u041e\u0431\u0440\u043e\u0431\u043a\u0430 \u0437\u0432\u0443\u043a\u0443", "\u0412\u0438\u043c\u043a\u043d\u0456\u0442\u044c \u0434\u043b\u044f \u043f\u0440\u044f\u043c\u043e\u0457 \u043f\u0435\u0440\u0435\u0434\u0430\u0447\u0456 \u0437\u0432\u0443\u043a\u0443 \u0432 \u043e\u0431\u0445\u0456\u0434 \u043e\u0431\u0440\u043e\u0431\u043a\u0438 Surround \u0456 3D"],
}

# Slots 1500..1524 in HMIConnectivityEvoHigh (text ids 2501500..2501524):
#  0: TEXT_TITLE                (2501500)
#  1: TEXT_SPATIAL              (2501501)
#  2: TEXT_SPATIAL_HINT         (2501502)
#  3: TEXT_UPMIX                (2501503)
#  4: TEXT_UPMIX_OFF            (2501504)
#  5: TEXT_UPMIX_NORMAL         (2501505)
#  6: TEXT_UPMIX_INTENSE        (2501506)
#  7: TEXT_UPMIX_HINT           (2501507)
#  8: TEXT_ALTSCREEN            (2501508)
#  9: TEXT_ALTSCREEN_HINT       (2501509)
# 10: TEXT_ALT_LAYOUT           (2501510)
# 11: TEXT_ALT_LAYOUT_LEFT      (2501511)
# 12: TEXT_ALT_LAYOUT_CENTER    (2501512)
# 13: TEXT_ALT_LAYOUT_RIGHT     (2501513)
# 14: TEXT_ALT_LAYOUT_HINT      (2501514)
# 15: TEXT_RGI_ENABLED          (2501515)
# 16: TEXT_RGI_ENABLED_HINT     (2501516)
# 17: TEXT_ALT_URL              (2501517)
# 18: TEXT_ALT_URL_MAP_WHEN_RGI (2501518)
# 19: TEXT_ALT_URL_CARDS_ALWAYS (2501519)
# 20: TEXT_ALT_URL_HINT         (2501520)
# 21: TEXT_RGI_FAR              (2501521)
# 22: TEXT_RGI_FAR_NEXT         (2501522)
# 23: TEXT_RGI_FAR_STRAIGHT     (2501523)
# 24: TEXT_RGI_FAR_HINT         (2501524)
CM_TEXTS = {
    "en": [
        "CarPlay settings",
        "Spatial Audio",
        "Play multichannel 5.1 audio in supported apps",
        "UpMix",
        "Off",
        "Normal",
        "Intense",
        "Expand stereo audio into 5.1 surround sound",
        "Maps on Cluster",
        "Show CarPlay maps on the instrument cluster",
        "Maneuver Cards Position",
        "Left",
        "Center",
        "Right",
        "Choose where turn cards and arrival time appear on the map",
        "Route Guidance",
        "Show turn-by-turn directions on the cluster and Head-Up Display",
        "Map Cards during Guidance",
        "Hidden",
        "Shown",
        "Hide CarPlay turn cards on the map when Route Guidance is active",
        "Guidance Maneuver Preview",
        "Always next maneuver",
        "Follow road when far",
        "Show the next turn in advance, or a straight arrow until you get closer",
    ],
    "de": [
        "CarPlay-Einstellungen",
        "Spatial Audio",
        "Mehrkanal-Audio (5.1) in unterst\u00fctzten Apps wiedergeben",
        "UpMix",
        "Aus",
        "Normal",
        "Intensiv",
        "Stereoton auf 5.1-Surround-Sound erweitern",
        "Karten im Kombiinstrument",
        "CarPlay-Karten im Kombiinstrument anzeigen",
        "Kartenposition",
        "Links",
        "Mitte",
        "Rechts",
        "Position f\u00fcr Abbiegekarten und Ankunftszeit auf der Karte w\u00e4hlen",
        "Zielf\u00fchrung",
        "Abbiegehinweise im Kombiinstrument und Head-up-Display anzeigen",
        "Karten bei F\u00fchrung",
        "Ausgeblendet",
        "Angezeigt",
        "CarPlay-Abbiegekarten auf der Karte bei aktiver Zielf\u00fchrung ausblenden",
        "Ferne Man\u00f6ver",
        "Anzeigen",
        "Ausblenden",
        "N\u00e4chste Abbiegung vorab anzeigen oder Geradeauspfeil bis kurz davor",
    ],
    "ru": [
        "\u041d\u0430\u0441\u0442\u0440\u043e\u0439\u043a\u0438 CarPlay",
        "Spatial Audio",
        "\u0412\u043e\u0441\u043f\u0440\u043e\u0438\u0437\u0432\u043e\u0434\u0438\u0442\u044c \u043c\u043d\u043e\u0433\u043e\u043a\u0430\u043d\u0430\u043b\u044c\u043d\u044b\u0439 \u0437\u0432\u0443\u043a 5.1 \u0432 \u043f\u043e\u0434\u0434\u0435\u0440\u0436\u0438\u0432\u0430\u0435\u043c\u044b\u0445 \u043f\u0440\u0438\u043b\u043e\u0436\u0435\u043d\u0438\u044f\u0445",
        "UpMix",
        "\u0412\u044b\u043a\u043b.",
        "\u041e\u0431\u044b\u0447\u043d\u044b\u0439",
        "\u0418\u043d\u0442\u0435\u043d\u0441\u0438\u0432\u043d\u044b\u0439",
        "\u041f\u0440\u0435\u043e\u0431\u0440\u0430\u0437\u043e\u0432\u044b\u0432\u0430\u0442\u044c \u0441\u0442\u0435\u0440\u0435\u043e\u0437\u0432\u0443\u043a \u0432 \u043e\u0431\u044a\u0451\u043c\u043d\u043e\u0435 \u0437\u0432\u0443\u0447\u0430\u043d\u0438\u0435 5.1",
        "\u041a\u0430\u0440\u0442\u044b \u043d\u0430 \u043f\u0440\u0438\u0431\u043e\u0440\u043d\u043e\u0439 \u043f\u0430\u043d\u0435\u043b\u0438",
        "\u041f\u043e\u043a\u0430\u0437\u044b\u0432\u0430\u0442\u044c \u043a\u0430\u0440\u0442\u044b CarPlay \u043d\u0430 \u043f\u0440\u0438\u0431\u043e\u0440\u043d\u043e\u0439 \u043f\u0430\u043d\u0435\u043b\u0438",
        "\u041f\u043e\u0437\u0438\u0446\u0438\u044f \u043a\u0430\u0440\u0442\u043e\u0447\u0435\u043a",
        "\u0421\u043b\u0435\u0432\u0430",
        "\u041f\u043e \u0446\u0435\u043d\u0442\u0440\u0443",
        "\u0421\u043f\u0440\u0430\u0432\u0430",
        "\u0412\u044b\u0431\u0435\u0440\u0438\u0442\u0435, \u0433\u0434\u0435 \u043d\u0430 \u043a\u0430\u0440\u0442\u0435 \u043f\u043e\u043a\u0430\u0437\u044b\u0432\u0430\u0442\u044c \u043c\u0430\u043d\u0451\u0432\u0440\u044b \u0438 \u0432\u0440\u0435\u043c\u044f \u043f\u0440\u0438\u0431\u044b\u0442\u0438\u044f",
        "\u0412\u0435\u0434\u0435\u043d\u0438\u0435 \u043f\u043e \u043c\u0430\u0440\u0448\u0440\u0443\u0442\u0443",
        "\u041f\u043e\u043a\u0430\u0437\u044b\u0432\u0430\u0442\u044c \u043c\u0430\u043d\u0451\u0432\u0440\u044b \u043d\u0430 \u043f\u0440\u0438\u0431\u043e\u0440\u043d\u043e\u0439 \u043f\u0430\u043d\u0435\u043b\u0438 \u0438 \u043f\u0440\u043e\u0435\u043a\u0446\u0438\u043e\u043d\u043d\u043e\u043c \u0434\u0438\u0441\u043f\u043b\u0435\u0435",
        "\u041a\u0430\u0440\u0442\u043e\u0447\u043a\u0438 \u043c\u0430\u0440\u0448\u0440\u0443\u0442\u0430",
        "\u0421\u043a\u0440\u044b\u0442\u044b",
        "\u041f\u043e\u043a\u0430\u0437\u0430\u043d\u044b",
        "\u0421\u043a\u0440\u044b\u0432\u0430\u0442\u044c \u043a\u0430\u0440\u0442\u043e\u0447\u043a\u0438 \u043c\u0430\u043d\u0451\u0432\u0440\u043e\u0432 CarPlay \u043d\u0430 \u043a\u0430\u0440\u0442\u0435, \u043a\u043e\u0433\u0434\u0430 \u0430\u043a\u0442\u0438\u0432\u043d\u043e \u0432\u0435\u0434\u0435\u043d\u0438\u0435",
        "\u0414\u0430\u043b\u044c\u043d\u0438\u0435 \u043c\u0430\u043d\u0451\u0432\u0440\u044b",
        "\u041f\u043e\u043a\u0430\u0437\u044b\u0432\u0430\u0442\u044c",
        "\u0421\u043a\u0440\u044b\u0432\u0430\u0442\u044c",
        "\u041f\u043e\u043a\u0430\u0437\u044b\u0432\u0430\u0442\u044c \u0441\u043b\u0435\u0434\u0443\u044e\u0449\u0438\u0439 \u043f\u043e\u0432\u043e\u0440\u043e\u0442 \u0437\u0430\u0440\u0430\u043d\u0435\u0435 \u0438\u043b\u0438 \u0441\u0442\u0440\u0435\u043b\u043a\u0443 \u043f\u0440\u044f\u043c\u043e \u0434\u043e \u0441\u0431\u043b\u0438\u0436\u0435\u043d\u0438\u044f",
    ],
    "uk": [
        "\u041d\u0430\u043b\u0430\u0448\u0442\u0443\u0432\u0430\u043d\u043d\u044f CarPlay",
        "Spatial Audio",
        "\u0412\u0456\u0434\u0442\u0432\u043e\u0440\u044e\u0432\u0430\u0442\u0438 \u0431\u0430\u0433\u0430\u0442\u043e\u043a\u0430\u043d\u0430\u043b\u044c\u043d\u0438\u0439 \u0437\u0432\u0443\u043a 5.1 \u0443 \u043f\u0456\u0434\u0442\u0440\u0438\u043c\u0443\u0432\u0430\u043d\u0438\u0445 \u0434\u043e\u0434\u0430\u0442\u043a\u0430\u0445",
        "UpMix",
        "\u0412\u0438\u043c\u043a.",
        "\u0417\u0432\u0438\u0447\u0430\u0439\u043d\u0438\u0439",
        "\u0406\u043d\u0442\u0435\u043d\u0441\u0438\u0432\u043d\u0438\u0439",
        "\u041f\u0435\u0440\u0435\u0442\u0432\u043e\u0440\u044e\u0432\u0430\u0442\u0438 \u0441\u0442\u0435\u0440\u0435\u043e\u0437\u0432\u0443\u043a \u0432 \u043e\u0431'\u0454\u043c\u043d\u0435 \u0437\u0432\u0443\u0447\u0430\u043d\u043d\u044f 5.1",
        "\u041a\u0430\u0440\u0442\u0438 \u043d\u0430 \u043f\u0430\u043d\u0435\u043b\u0456 \u043f\u0440\u0438\u043b\u0430\u0434\u0456\u0432",
        "\u041f\u043e\u043a\u0430\u0437\u0443\u0432\u0430\u0442\u0438 \u043a\u0430\u0440\u0442\u0438 CarPlay \u043d\u0430 \u043f\u0430\u043d\u0435\u043b\u0456 \u043f\u0440\u0438\u043b\u0430\u0434\u0456\u0432",
        "\u041f\u043e\u0437\u0438\u0446\u0456\u044f \u043a\u0430\u0440\u0442\u043e\u043a",
        "\u041b\u0456\u0432\u043e\u0440\u0443\u0447",
        "\u041f\u043e \u0446\u0435\u043d\u0442\u0440\u0443",
        "\u041f\u0440\u0430\u0432\u043e\u0440\u0443\u0447",
        "\u0412\u0438\u0431\u0435\u0440\u0456\u0442\u044c, \u0434\u0435 \u043d\u0430 \u043a\u0430\u0440\u0442\u0456 \u043f\u043e\u043a\u0430\u0437\u0443\u0432\u0430\u0442\u0438 \u043c\u0430\u043d\u0435\u0432\u0440\u0438 \u0442\u0430 \u0447\u0430\u0441 \u043f\u0440\u0438\u0431\u0443\u0442\u0442\u044f",
        "\u0412\u0435\u0434\u0435\u043d\u043d\u044f \u043f\u043e \u043c\u0430\u0440\u0448\u0440\u0443\u0442\u0443",
        "\u041f\u043e\u043a\u0430\u0437\u0443\u0432\u0430\u0442\u0438 \u043c\u0430\u043d\u0435\u0432\u0440\u0438 \u043d\u0430 \u043f\u0430\u043d\u0435\u043b\u0456 \u043f\u0440\u0438\u043b\u0430\u0434\u0456\u0432 \u0456 \u043f\u0440\u043e\u0435\u043a\u0446\u0456\u0439\u043d\u043e\u043c\u0443 \u0434\u0438\u0441\u043f\u043b\u0435\u0457",
        "\u041a\u0430\u0440\u0442\u043a\u0438 \u043c\u0430\u0440\u0448\u0440\u0443\u0442\u0443",
        "\u041f\u0440\u0438\u0445\u043e\u0432\u0430\u043d\u0456",
        "\u041f\u043e\u043a\u0430\u0437\u0430\u043d\u0456",
        "\u041f\u0440\u0438\u0445\u043e\u0432\u0443\u0432\u0430\u0442\u0438 \u043a\u0430\u0440\u0442\u043a\u0438 \u043c\u0430\u043d\u0435\u0432\u0440\u0456\u0432 CarPlay \u043d\u0430 \u043a\u0430\u0440\u0442\u0456 \u043f\u0456\u0434 \u0447\u0430\u0441 \u0430\u043a\u0442\u0438\u0432\u043d\u043e\u0433\u043e \u0432\u0435\u0434\u0435\u043d\u043d\u044f",
        "\u0414\u0430\u043b\u044c\u043d\u0456 \u043c\u0430\u043d\u0435\u0432\u0440\u0438",
        "\u041f\u043e\u043a\u0430\u0437\u0443\u0432\u0430\u0442\u0438",
        "\u041f\u0440\u0438\u0445\u043e\u0432\u0443\u0432\u0430\u0442\u0438",
        "\u041f\u043e\u043a\u0430\u0437\u0443\u0432\u0430\u0442\u0438 \u043d\u0430\u0441\u0442\u0443\u043f\u043d\u0438\u0439 \u043f\u043e\u0432\u043e\u0440\u043e\u0442 \u0437\u0430\u0437\u0434\u0430\u043b\u0435\u0433\u0456\u0434\u044c \u0430\u0431\u043e \u0441\u0442\u0440\u0456\u043b\u043a\u0443 \u043f\u0440\u044f\u043c\u043e \u0434\u043e \u043d\u0430\u0431\u043b\u0438\u0436\u0435\u043d\u043d\u044f",
    ],
    "cs": [
        "Nastaven\u00ed CarPlay",
        "Spatial Audio",
        "P\u0159ehr\u00e1vat v\u00edcekan\u00e1lov\u00fd zvuk 5.1 v podporovan\u00fdch aplikac\u00edch",
        "UpMix",
        "Vyp.",
        "Norm\u00e1ln\u00ed",
        "Intenzivn\u00ed",
        "P\u0159ev\u00e1d\u011bt stereofonn\u00ed zvuk na prostorov\u00fd zvuk 5.1",
        "Mapy v p\u0159\u00edstrojov\u00e9m \u0161t\u00edtu",
        "Zobrazovat mapy CarPlay na p\u0159\u00edstrojov\u00e9m \u0161t\u00edtu",
        "Pozice karet man\u00e9vr\u016f",
        "Vlevo",
        "Uprost\u0159ed",
        "Vpravo",
        "Vyberte um\u00edst\u011bn\u00ed karet man\u00e9vr\u016f a \u010dasu p\u0159\u00edjezdu na map\u011b",
        "Nav\u00e1d\u011bn\u00ed k c\u00edli",
        "Zobrazovat pokyny navigace na p\u0159\u00edstrojov\u00e9m \u0161t\u00edtu a displeji HUD",
        "Karty p\u0159i navigaci",
        "Skryt\u00e9",
        "Zobrazen\u00e9",
        "Skr\u00fdt karty man\u00e9vr\u016f CarPlay na map\u011b p\u0159i aktivn\u00edm nav\u00e1d\u011bn\u00ed",
        "Vzd\u00e1len\u00e9 man\u00e9vry",
        "V\u017edy dal\u0161\u00ed man\u00e9vr",
        "Rovn\u011b, kdy\u017e daleko",
        "Zobrazit dal\u0161\u00ed odbo\u010dku p\u0159edem, nebo \u0161ipku rovn\u011b a\u017e do p\u0159ibl\u00ed\u017een\u00ed",
    ],
    "es": [
        "Ajustes de CarPlay",
        "Spatial Audio",
        "Reproduce audio multicanal 5.1 en las apps compatibles",
        "UpMix",
        "Desactivado",
        "Normal",
        "Intenso",
        "Convierte el audio est\u00e9reo en sonido envolvente 5.1",
        "Mapas en el cuadro",
        "Muestra los mapas de CarPlay en el cuadro de instrumentos",
        "Posici\u00f3n tarjetas",
        "Izquierda",
        "Centro",
        "Derecha",
        "Elige d\u00f3nde mostrar las indicaciones y la hora de llegada en el mapa",
        "Gu\u00eda al destino",
        "Muestra las indicaciones giro a giro en el cuadro y el Head-Up Display",
        "Tarjetas en gu\u00eda",
        "Ocultas",
        "Visibles",
        "Oculta las tarjetas de CarPlay en el mapa cuando la gu\u00eda est\u00e1 activa",
        "Maniobras lejanas",
        "Siguiente maniobra",
        "Recto si est\u00e1 lejos",
        "Muestra el pr\u00f3ximo giro por adelantado o una flecha recto hasta acercarte",
    ],
    "fr": [
        "R\u00e9glages CarPlay",
        "Spatial Audio",
        "Lire l'audio multicanal 5.1 dans les apps compatibles",
        "UpMix",
        "D\u00e9sactiv\u00e9",
        "Normal",
        "Intense",
        "Convertir l'audio st\u00e9r\u00e9o en son surround 5.1",
        "Cartes sur le combin\u00e9",
        "Afficher les cartes CarPlay sur le combin\u00e9 d'instruments",
        "Position des cartes",
        "Gauche",
        "Centre",
        "Droite",
        "Choisir o\u00f9 afficher les consignes et l'heure d'arriv\u00e9e sur la carte",
        "Guidage routier",
        "Afficher les instructions de navigation sur le combin\u00e9 et l'affichage t\u00eate haute",
        "Cartes en guidage",
        "Masqu\u00e9es",
        "Affich\u00e9es",
        "Masquer les cartes de man\u0153uvre CarPlay sur la carte pendant le guidage",
        "Man\u0153uvres lointaines",
        "Prochaine man\u0153uvre",
        "Tout droit si loin",
        "Afficher le prochain virage \u00e0 l'avance ou une fl\u00e8che tout droit avant d'approcher",
    ],
    "it": [
        "Impostazioni CarPlay",
        "Spatial Audio",
        "Riproduce audio multicanale 5.1 nelle app compatibili",
        "UpMix",
        "Off",
        "Normale",
        "Intenso",
        "Converte l'audio stereo in audio surround 5.1",
        "Mappe sul quadro strumenti",
        "Mostra le mappe di CarPlay sul quadro strumenti",
        "Posizione schede",
        "Sinistra",
        "Centro",
        "Destra",
        "Scegli dove mostrare le indicazioni e l'ora di arrivo sulla mappa",
        "Guida a destinazione",
        "Mostra le indicazioni di svolta sul quadro e sull'Head-Up Display",
        "Schede in guida",
        "Nascoste",
        "Mostrate",
        "Nasconde le schede di svolta CarPlay sulla mappa durante la guida",
        "Anteprima manovra",
        "Sempre prossima manovra",
        "Dritto se lontano",
        "Mostra la prossima svolta in anticipo o una freccia dritto finch\u00e9 ti avvicini",
    ],
    "nl": [
        "CarPlay-instellingen",
        "Spatial Audio",
        "Speel meerkanaals 5.1-audio af in ondersteunde apps",
        "UpMix",
        "Uit",
        "Normaal",
        "Intens",
        "Zet stereogeluid om naar 5.1 surround sound",
        "Kaarten op instrumentenpaneel",
        "Toon CarPlay-kaarten op het instrumentenpaneel",
        "Kaartpositie",
        "Links",
        "Midden",
        "Rechts",
        "Kies waar afslagkaarten en aankomsttijd op de kaart verschijnen",
        "Routebegeleiding",
        "Toon navigatie-aanwijzingen op het instrumentenpaneel en Head-Up Display",
        "Kaarten bij route",
        "Verborgen",
        "Weergegeven",
        "Verberg CarPlay-afslagkaarten op de kaart tijdens actieve begeleiding",
        "Verre manoeuvres",
        "Volgende manoeuvre",
        "Rechtdoor als ver",
        "Toon de volgende afslag vooraf of een pijl rechtdoor tot je dichterbij bent",
    ],
    "pl": [
        "Ustawienia CarPlay",
        "Spatial Audio",
        "Odtwarzaj wielokana\u0142owy d\u017awi\u0119k 5.1 w obs\u0142ugiwanych aplikacjach",
        "UpMix",
        "Wy\u0142.",
        "Normalny",
        "Intensywny",
        "Przekszta\u0142caj d\u017awi\u0119k stereo w d\u017awi\u0119k przestrzenny 5.1",
        "Mapy na zestawie wska\u017anik\u00f3w",
        "Pokazuj mapy CarPlay na zestawie wska\u017anik\u00f3w",
        "Pozycja kart manewr\u00f3w",
        "Po lewej",
        "Na \u015brodku",
        "Po prawej",
        "Wybierz miejsce wy\u015bwietlania manewr\u00f3w i czasu przyjazdu na mapie",
        "Prowadzenie do celu",
        "Pokazuj wskaz\u00f3wki nawigacji na zestawie wska\u017anik\u00f3w i wy\u015bwietlaczu HUD",
        "Karty podczas jazdy",
        "Ukryte",
        "Widoczne",
        "Ukrywaj karty manewr\u00f3w CarPlay na mapie podczas aktywnego prowadzenia",
        "Dalekie manewry",
        "Zawsze nast\u0119pny manewr",
        "Prosto, gdy daleko",
        "Pokazuj nast\u0119pny skr\u0119t z wyprzedzeniem lub strza\u0142k\u0119 prosto do zbli\u017cenia si\u0119",
    ],
    "pt": [
        "Defini\u00e7\u00f5es do CarPlay",
        "Spatial Audio",
        "Reproduz \u00e1udio multicanal 5.1 nas aplica\u00e7\u00f5es compat\u00edveis",
        "UpMix",
        "Desligado",
        "Normal",
        "Intenso",
        "Converte o \u00e1udio est\u00e9reo em som surround 5.1",
        "Mapas no painel de instrumentos",
        "Mostra os mapas do CarPlay no painel de instrumentos",
        "Posi\u00e7\u00e3o dos cart\u00f5es",
        "Esquerda",
        "Centro",
        "Direita",
        "Escolha onde mostrar as indica\u00e7\u00f5es e a hora de chegada no mapa",
        "Orienta\u00e7\u00e3o de rota",
        "Mostra indica\u00e7\u00f5es de navega\u00e7\u00e3o no painel e no Head-Up Display",
        "Cart\u00f5es na rota",
        "Ocultos",
        "Vis\u00edveis",
        "Oculta os cart\u00f5es de manobra do CarPlay no mapa durante a orienta\u00e7\u00e3o",
        "Manobras distantes",
        "Pr\u00f3xima manobra",
        "Em frente se longe",
        "Mostra a pr\u00f3xima curva antecipadamente ou uma seta em frente at\u00e9 se aproximar",
    ],
    "tr": [
        "CarPlay ayarlar\u0131",
        "Spatial Audio",
        "Desteklenen uygulamalarda \u00e7ok kanall\u0131 5.1 ses \u00e7alar",
        "UpMix",
        "Kapal\u0131",
        "Normal",
        "Yo\u011fun",
        "Stereo sesi 5.1 \u00e7evresel sese d\u00f6n\u00fc\u015ft\u00fcr\u00fcr",
        "G\u00f6sterge panelinde haritalar",
        "CarPlay haritalar\u0131n\u0131 g\u00f6sterge panelinde g\u00f6sterir",
        "Kart konumu",
        "Sol",
        "Orta",
        "Sa\u011f",
        "Haritada d\u00f6n\u00fc\u015f kartlar\u0131n\u0131n ve var\u0131\u015f s\u00fcresinin konumunu se\u00e7in",
        "Rota rehberli\u011fi",
        "D\u00f6n\u00fc\u015f y\u00f6nlendirmelerini g\u00f6sterge panelinde ve Head-Up Display'de g\u00f6sterir",
        "Rota kartlar\u0131",
        "Gizli",
        "G\u00f6r\u00fcn\u00fcr",
        "Rota rehberli\u011fi etkinken haritadaki CarPlay d\u00f6n\u00fc\u015f kartlar\u0131n\u0131 gizler",
        "Manevra \u00f6nizlemesi",
        "Sonraki manevra",
        "Uzaktayken d\u00fcz ok",
        "Sonraki d\u00f6n\u00fc\u015f\u00fc \u00f6nceden veya d\u00f6n\u00fc\u015fe yakla\u015fana kadar d\u00fcz ok g\u00f6sterir",
    ],
    "zh": [
        "CarPlay \u8bbe\u7f6e",
        "\u7a7a\u95f4\u97f3\u9891 (Spatial Audio)",
        "\u5728\u652f\u6301\u7684\u5e94\u7528\u4e2d\u64ad\u653e 5.1 \u591a\u58f0\u9053\u97f3\u9891",
        "UpMix \u73af\u7ed5\u4e0a\u6df7",
        "\u5173\u95ed",
        "\u6807\u51c6",
        "\u5f3a\u70c8",
        "\u5c06\u7acb\u4f53\u58f0\u97f3\u9891\u6269\u5c55\u4e3a 5.1 \u73af\u7ed5\u58f0",
        "\u4eea\u8868\u76d8\u5730\u56fe",
        "\u5728\u4eea\u8868\u76d8\u4e0a\u663e\u793a CarPlay \u5730\u56fe",
        "\u5bfc\u822a\u5361\u7247\u4f4d\u7f6e",
        "\u5de6\u4fa7",
        "\u5c45\u4e2d",
        "\u53f3\u4fa7",
        "\u9009\u62e9\u5bfc\u822a\u5361\u7247\u548c\u5230\u8fbe\u65f6\u95f4\u5728\u5730\u56fe\u4e0a\u7684\u663e\u793a\u4f4d\u7f6e",
        "\u8def\u7ebf\u5f15\u5bfc",
        "\u5728\u4eea\u8868\u76d8\u548c\u62ac\u5934\u663e\u793a\u4e0a\u663e\u793a\u5bfc\u822a\u6307\u793a",
        "\u5bfc\u822a\u65f6\u5730\u56fe\u5361\u7247",
        "\u9690\u85cf",
        "\u663e\u793a",
        "\u8def\u7ebf\u5f15\u5bfc\u5f00\u542f\u65f6\u9690\u85cf\u5730\u56fe\u4e0a\u7684 CarPlay \u5bfc\u822a\u5361\u7247",
        "\u5bfc\u822a\u8f6c\u5411\u9884\u89c8",
        "\u59cb\u7ec8\u663e\u793a\u4e0b\u4e00\u8f6c\u5411",
        "\u8ddd\u79bb\u8f83\u8fdc\u65f6\u663e\u793a\u76f4\u884c",
        "\u63d0\u524d\u663e\u793a\u4e0b\u4e00\u8f6c\u5411\uff0c\u6216\u5728\u63a5\u8fd1\u8def\u53e3\u524d\u663e\u793a\u76f4\u884c\u7bad\u5934",
    ],
    "zh_HK": [
        "CarPlay \u8a2d\u5b9a",
        "\u7a7a\u9593\u97f3\u8a0a (Spatial Audio)",
        "\u5728\u652f\u63f4\u7684 App \u4e2d\u64ad\u653e 5.1 \u591a\u8072\u9053\u97f3\u8a0a",
        "UpMix \u74b0\u7e5e\u4e0a\u6df7",
        "\u95dc\u9589",
        "\u6a19\u6e96",
        "\u5f37\u70c8",
        "\u5c07\u7acb\u9ad4\u8072\u97f3\u8a0a\u64f4\u5c55\u70ba 5.1 \u74b0\u7e5e\u8072",
        "\u5100\u9336\u677f\u5730\u5716",
        "\u5728\u5100\u9336\u677f\u4e0a\u986f\u793a CarPlay \u5730\u5716",
        "\u5c0e\u822a\u5361\u7247\u4f4d\u7f6e",
        "\u5de6\u5074",
        "\u7f6e\u4e2d",
        "\u53f3\u5074",
        "\u9078\u64c7\u5c0e\u822a\u5361\u7247\u548c\u5230\u9054\u6642\u9593\u5728\u5730\u5716\u4e0a\u7684\u986f\u793a\u4f4d\u7f6e",
        "\u8def\u7dda\u5f15\u5c0e",
        "\u5728\u5100\u9336\u677f\u548c\u62ac\u982d\u986f\u793a\u5668\u4e0a\u986f\u793a\u5c0e\u822a\u6307\u793a",
        "\u5c0e\u822a\u6642\u5730\u5716\u5361\u7247",
        "\u96b1\u85cf",
        "\u986f\u793a",
        "\u8def\u7dda\u5f15\u5c0e\u958b\u555f\u6642\u96b1\u85cf\u5730\u5716\u4e0a\u7684 CarPlay \u5c0e\u822a\u5361\u7247",
        "\u5c0e\u822a\u8f49\u5411\u9810\u89bd",
        "\u59cb\u7d42\u986f\u793a\u4e0b\u4e00\u8f49\u5411",
        "\u8ddd\u96e2\u8f03\u9060\u6642\u986f\u793a\u76f4\u884c",
        "\u63d0\u524d\u986f\u793a\u4e0b\u4e00\u8f49\u5411\uff0c\u6216\u5728\u63a5\u8fd1\u8def\u53e3\u524d\u986f\u793a\u76f4\u884c\u7bad\u982d",
    ],
}

# Slots 1525..1559 in HMIConnectivityEvoHigh (text ids 2501525..2501559),
# kept in lockstep with CarPlaySettingsUi.FALLBACK_TEXTS:
# 25: TEXT_WIRELESS_CARPLAY       (2501525)
# 26: TEXT_WIRELESS_CARPLAY_HINT  (2501526)
# 27: TEXT_USB_CARPLAY            (2501527)
# 28: TEXT_USB_CARPLAY_HINT       (2501528)
# 29: TEXT_KEY_MENU               (2501529)
# 30: TEXT_KEY_HINT               (2501530)
# 31: TEXT_TOUCHPAD_MODE          (2501531)
# 32: TEXT_TOUCHPAD_MODE_CURSOR   (2501532)
# 33: TEXT_TOUCHPAD_MODE_DPAD     (2501533)
# 34: TEXT_TOUCHPAD_MODE_HINT     (2501534)
# 35: TEXT_SECTION_CONNECTION     (2501535)
# 36: TEXT_SECTION_AUDIO          (2501536)
# 37: TEXT_SECTION_CLUSTER        (2501537)
# 38: TEXT_SECTION_CONTROLS       (2501538)
# 39: TEXT_WIFI_INTERNET          (2501539)
# 40: TEXT_WIFI_INTERNET_HINT     (2501540)
# 41: TEXT_CURSOR_SPEED           (2501541)
# 42: TEXT_CURSOR_SPEED_VERY_SLOW (2501542)
# 43: TEXT_CURSOR_SPEED_SLOW      (2501543)
# 44: TEXT_CURSOR_SPEED_NORMAL    (2501544)
# 45: TEXT_CURSOR_SPEED_FAST      (2501545)
# 46: TEXT_CURSOR_SPEED_HINT      (2501546)
# 47: TEXT_KEY_HOLD               (2501547)
# 48: TEXT_KEY_HOLD_HINT          (2501548)
# 49: TEXT_KEY_BACK               (2501549)
# 50: TEXT_KEY_NAV                (2501550)
# 51: TEXT_KEY_MEDIA              (2501551)
# 52: TEXT_KEY_TEL                (2501552)
# 53: TEXT_KEY_RADIO              (2501553)
# 54: TEXT_KEY_BACK_HINT          (2501554)
# 55: TEXT_KEY_ACTION_HOME        (2501555)
# 56: TEXT_KEY_ACTION_MAPS        (2501556)
# 57: TEXT_KEY_ACTION_MEDIA       (2501557)
# 58: TEXT_KEY_ACTION_NOWPLAYING  (2501558)
# 59: TEXT_KEY_ACTION_PHONE       (2501559)
CM_TEXTS_EXTRA = {
    "en": [
        "Wireless CarPlay",
        "Allow wireless CarPlay connections (first connected phone stays active)",
        "USB CarPlay",
        "Allow wired CarPlay over USB (uncheck to use USB for charging only)",
        "MENU Key",
        "CarPlay screen a short press opens while CarPlay is connected (Off = car function)",
        "Touchpad Mode",
        "Cursor",
        "D-pad",
        "Move a cursor and press the knob to click, or swipe to move the selection",
        "Connection",
        "Audio",
        "Cluster & Navigation",
        "Controls",
        "Car Wi-Fi Internet",
        "Use car SIM internet over CarPlay Wi-Fi; waits for SIM on cold boot (off = iPhone cellular)",
        "Cursor Speed",
        "Very Slow",
        "Slow",
        "Normal",
        "Fast",
        "Adjust how fast the touchpad cursor moves across the screen",
        "Hold Key for Car Function",
        "Press and hold a key that opens CarPlay to use its car function instead",
        "BACK Key",
        "NAV Key",
        "MEDIA Key",
        "TEL Key",
        "RADIO Key",
        "CarPlay screen a short press opens on the CarPlay screen (Off = CarPlay Back)",
        "CarPlay Home",
        "Maps",
        "Media App",
        "Now Playing",
        "Phone",
    ],
    "de": [
        "Kabelloses CarPlay",
        "Kabellose CarPlay-Verbindungen zulassen (erstes verbundenes Telefon bleibt aktiv)",
        "USB-CarPlay",
        "Kabelgebundenes CarPlay \u00fcber USB zulassen (deaktivieren zum reinen Laden)",
        "MENU-Taste",
        "CarPlay-Bereich, den ein kurzer Druck \u00f6ffnet, solange CarPlay verbunden ist (Aus = Fahrzeugfunktion)",
        "Touchpad-Modus",
        "Cursor",
        "Steuerkreuz",
        "Cursor bewegen und Drehregler dr\u00fccken, oder wischen zum Ausw\u00e4hlen",
        "Verbindung",
        "Audio",
        "Kombiinstrument & Navigation",
        "Bedienung",
        "Fahrzeug-WLAN-Internet",
        "Fahrzeug-SIM-Internet im CarPlay-WLAN nutzen; wartet beim Kaltstart auf SIM (Aus = Mobilfunk)",
        "Cursorgeschwindigkeit",
        "Sehr langsam",
        "Langsam",
        "Normal",
        "Schnell",
        "Bewegungsgeschwindigkeit des Touchpad-Cursors anpassen",
        "Halten f\u00fcr Fahrzeugfunktion",
        "Eine Taste, die CarPlay \u00f6ffnet, gedr\u00fcckt halten, um ihre Fahrzeugfunktion zu nutzen",
        "BACK-Taste",
        "NAV-Taste",
        "MEDIA-Taste",
        "TEL-Taste",
        "RADIO-Taste",
        "CarPlay-Bereich, den ein kurzer Druck in CarPlay \u00f6ffnet (Aus = Zur\u00fcck in CarPlay)",
        "CarPlay-Home",
        "Karten",
        "Medien-App",
        "Aktuelle Wiedergabe",
        "Telefon",
    ],
    "ru": [
        "\u0411\u0435\u0441\u043f\u0440\u043e\u0432\u043e\u0434\u043d\u043e\u0439 CarPlay",
        "\u0420\u0430\u0437\u0440\u0435\u0448\u0438\u0442\u044c \u0431\u0435\u0441\u043f\u0440\u043e\u0432\u043e\u0434\u043d\u043e\u0435 \u043f\u043e\u0434\u043a\u043b\u044e\u0447\u0435\u043d\u0438\u0435 CarPlay (\u043f\u0435\u0440\u0432\u044b\u0439 \u0442\u0435\u043b\u0435\u0444\u043e\u043d \u043e\u0441\u0442\u0430\u0451\u0442\u0441\u044f \u0430\u043a\u0442\u0438\u0432\u043d\u044b\u043c)",
        "USB CarPlay",
        "\u0420\u0430\u0437\u0440\u0435\u0448\u0438\u0442\u044c \u043f\u0440\u043e\u0432\u043e\u0434\u043d\u043e\u0439 CarPlay \u043f\u043e USB (\u043e\u0442\u043a\u043b\u044e\u0447\u0438\u0442\u0435, \u0447\u0442\u043e\u0431\u044b USB \u0442\u043e\u043b\u044c\u043a\u043e \u0437\u0430\u0440\u044f\u0436\u0430\u043b)",
        "\u041a\u043b\u0430\u0432\u0438\u0448\u0430 MENU",
        "\u042d\u043a\u0440\u0430\u043d CarPlay \u043f\u043e \u043a\u043e\u0440\u043e\u0442\u043a\u043e\u043c\u0443 \u043d\u0430\u0436\u0430\u0442\u0438\u044e, \u043f\u043e\u043a\u0430 CarPlay \u043f\u043e\u0434\u043a\u043b\u044e\u0447\u0451\u043d (\u0412\u044b\u043a\u043b. = \u0444\u0443\u043d\u043a\u0446\u0438\u044f \u0430\u0432\u0442\u043e\u043c\u043e\u0431\u0438\u043b\u044f)",
        "\u0420\u0435\u0436\u0438\u043c \u0442\u0430\u0447\u043f\u0430\u0434\u0430",
        "\u041a\u0443\u0440\u0441\u043e\u0440",
        "D-pad",
        "\u041a\u0443\u0440\u0441\u043e\u0440 \u0441 \u043d\u0430\u0436\u0430\u0442\u0438\u0435\u043c \u0448\u0430\u0439\u0431\u044b \u0438\u043b\u0438 \u0441\u0432\u0430\u0439\u043f\u044b \u043f\u043e \u044d\u043b\u0435\u043c\u0435\u043d\u0442\u0430\u043c",
        "\u041f\u043e\u0434\u043a\u043b\u044e\u0447\u0435\u043d\u0438\u0435",
        "\u0410\u0443\u0434\u0438\u043e",
        "\u041f\u0440\u0438\u0431\u043e\u0440\u043d\u0430\u044f \u043f\u0430\u043d\u0435\u043b\u044c \u0438 \u043d\u0430\u0432\u0438\u0433\u0430\u0446\u0438\u044f",
        "\u0423\u043f\u0440\u0430\u0432\u043b\u0435\u043d\u0438\u0435",
        "\u0418\u043d\u0442\u0435\u0440\u043d\u0435\u0442 \u0447\u0435\u0440\u0435\u0437 Wi-Fi \u0430\u0432\u0442\u043e",
        "\u0418\u043d\u0442\u0435\u0440\u043d\u0435\u0442 SIM-\u043a\u0430\u0440\u0442\u044b \u0430\u0432\u0442\u043e \u043f\u043e Wi-Fi CarPlay; \u043f\u0440\u0438 \u0441\u0442\u0430\u0440\u0442\u0435 \u0436\u0434\u0451\u0442 SIM (\u0432\u044b\u043a\u043b = \u0441\u043e\u0442\u043e\u0432\u0430\u044f iPhone)",
        "\u0421\u043a\u043e\u0440\u043e\u0441\u0442\u044c \u043a\u0443\u0440\u0441\u043e\u0440\u0430",
        "\u041e\u0447\u0435\u043d\u044c \u043c\u0435\u0434\u043b\u0435\u043d\u043d\u043e",
        "\u041c\u0435\u0434\u043b\u0435\u043d\u043d\u043e",
        "\u041e\u0431\u044b\u0447\u043d\u043e",
        "\u0411\u044b\u0441\u0442\u0440\u043e",
        "\u041d\u0430\u0441\u0442\u0440\u043e\u0439\u043a\u0430 \u0441\u043a\u043e\u0440\u043e\u0441\u0442\u0438 \u043f\u0435\u0440\u0435\u043c\u0435\u0449\u0435\u043d\u0438\u044f \u043a\u0443\u0440\u0441\u043e\u0440\u0430 \u0442\u0430\u0447\u043f\u0430\u0434\u0430 \u043f\u043e \u044d\u043a\u0440\u0430\u043d\u0443",
        "\u0423\u0434\u0435\u0440\u0436\u0430\u043d\u0438\u0435 \u2014 \u0444\u0443\u043d\u043a\u0446\u0438\u044f \u0430\u0432\u0442\u043e",
        "\u0423\u0434\u0435\u0440\u0436\u0438\u0432\u0430\u0439\u0442\u0435 \u043a\u043b\u0430\u0432\u0438\u0448\u0443, \u043e\u0442\u043a\u0440\u044b\u0432\u0430\u044e\u0449\u0443\u044e CarPlay, \u0447\u0442\u043e\u0431\u044b \u0432\u044b\u0437\u0432\u0430\u0442\u044c \u0435\u0451 \u0444\u0443\u043d\u043a\u0446\u0438\u044e \u0430\u0432\u0442\u043e\u043c\u043e\u0431\u0438\u043b\u044f",
        "\u041a\u043b\u0430\u0432\u0438\u0448\u0430 BACK",
        "\u041a\u043b\u0430\u0432\u0438\u0448\u0430 NAV",
        "\u041a\u043b\u0430\u0432\u0438\u0448\u0430 MEDIA",
        "\u041a\u043b\u0430\u0432\u0438\u0448\u0430 TEL",
        "\u041a\u043b\u0430\u0432\u0438\u0448\u0430 RADIO",
        "\u042d\u043a\u0440\u0430\u043d CarPlay \u043f\u043e \u043a\u043e\u0440\u043e\u0442\u043a\u043e\u043c\u0443 \u043d\u0430\u0436\u0430\u0442\u0438\u044e \u043d\u0430 \u044d\u043a\u0440\u0430\u043d\u0435 CarPlay (\u0412\u044b\u043a\u043b. = \u00ab\u041d\u0430\u0437\u0430\u0434\u00bb \u0432 CarPlay)",
        "\u0414\u043e\u043c\u043e\u0439 CarPlay",
        "\u041a\u0430\u0440\u0442\u044b",
        "\u041c\u0435\u0434\u0438\u0430\u043f\u0440\u0438\u043b\u043e\u0436\u0435\u043d\u0438\u0435",
        "\u0418\u0441\u043f\u043e\u043b\u043d\u044f\u0435\u0442\u0441\u044f",
        "\u0422\u0435\u043b\u0435\u0444\u043e\u043d",
    ],
    "uk": [
        "\u0411\u0435\u0437\u0434\u0440\u043e\u0442\u043e\u0432\u0438\u0439 CarPlay",
        "\u0414\u043e\u0437\u0432\u043e\u043b\u0438\u0442\u0438 \u0431\u0435\u0437\u0434\u0440\u043e\u0442\u043e\u0432\u0435 \u043f\u0456\u0434\u043a\u043b\u044e\u0447\u0435\u043d\u043d\u044f CarPlay (\u043f\u0435\u0440\u0448\u0438\u0439 \u0442\u0435\u043b\u0435\u0444\u043e\u043d \u0437\u0430\u043b\u0438\u0448\u0430\u0454\u0442\u044c\u0441\u044f \u0430\u043a\u0442\u0438\u0432\u043d\u0438\u043c)",
        "USB CarPlay",
        "\u0414\u043e\u0437\u0432\u043e\u043b\u0438\u0442\u0438 \u0434\u0440\u043e\u0442\u043e\u0432\u0438\u0439 CarPlay \u0447\u0435\u0440\u0435\u0437 USB (\u0432\u0438\u043c\u043a\u043d\u0456\u0442\u044c \u043b\u0438\u0448\u0435 \u0434\u043b\u044f \u0437\u0430\u0440\u044f\u0434\u0436\u0430\u043d\u043d\u044f)",
        "\u041a\u043b\u0430\u0432\u0456\u0448\u0430 MENU",
        "\u0415\u043a\u0440\u0430\u043d CarPlay \u0437\u0430 \u043a\u043e\u0440\u043e\u0442\u043a\u0438\u043c \u043d\u0430\u0442\u0438\u0441\u043a\u0430\u043d\u043d\u044f\u043c, \u043f\u043e\u043a\u0438 CarPlay \u043f\u0456\u0434\u043a\u043b\u044e\u0447\u0435\u043d\u043e (\u0412\u0438\u043c\u043a. = \u0444\u0443\u043d\u043a\u0446\u0456\u044f \u0430\u0432\u0442\u043e\u043c\u043e\u0431\u0456\u043b\u044f)",
        "\u0420\u0435\u0436\u0438\u043c \u0442\u0430\u0447\u043f\u0430\u0434\u0430",
        "\u041a\u0443\u0440\u0441\u043e\u0440",
        "D-pad",
        "\u041a\u0443\u0440\u0441\u043e\u0440 \u0456\u0437 \u043d\u0430\u0442\u0438\u0441\u043a\u0430\u043d\u043d\u044f\u043c \u0448\u0430\u0439\u0431\u0438 \u0430\u0431\u043e \u0441\u0432\u0430\u0439\u043f\u0438 \u043f\u043e \u0435\u043b\u0435\u043c\u0435\u043d\u0442\u0430\u0445",
        "\u041f\u0456\u0434\u043a\u043b\u044e\u0447\u0435\u043d\u043d\u044f",
        "\u0410\u0443\u0434\u0456\u043e",
        "\u041f\u0430\u043d\u0435\u043b\u044c \u043f\u0440\u0438\u043b\u0430\u0434\u0456\u0432 \u0456 \u043d\u0430\u0432\u0456\u0433\u0430\u0446\u0456\u044f",
        "\u041a\u0435\u0440\u0443\u0432\u0430\u043d\u043d\u044f",
        "\u0406\u043d\u0442\u0435\u0440\u043d\u0435\u0442 \u0447\u0435\u0440\u0435\u0437 Wi-Fi \u0430\u0432\u0442\u043e",
        "\u0406\u043d\u0442\u0435\u0440\u043d\u0435\u0442 SIM-\u043a\u0430\u0440\u0442\u0438 \u0430\u0432\u0442\u043e \u0447\u0435\u0440\u0435\u0437 Wi-Fi CarPlay; \u043f\u0440\u0438 \u0441\u0442\u0430\u0440\u0442\u0456 \u0447\u0435\u043a\u0430\u0454 SIM (\u0432\u0438\u043c\u043a = \u043c\u043e\u0431\u0456\u043b\u044c\u043d\u0438\u0439 iPhone)",
        "\u0428\u0432\u0438\u0434\u043a\u0456\u0441\u0442\u044c \u043a\u0443\u0440\u0441\u043e\u0440\u0430",
        "\u0414\u0443\u0436\u0435 \u043f\u043e\u0432\u0456\u043b\u044c\u043d\u043e",
        "\u041f\u043e\u0432\u0456\u043b\u044c\u043d\u043e",
        "\u0417\u0432\u0438\u0447\u0430\u0439\u043d\u043e",
        "\u0428\u0432\u0438\u0434\u043a\u043e",
        "\u041d\u0430\u043b\u0430\u0448\u0442\u0443\u0432\u0430\u043d\u043d\u044f \u0448\u0432\u0438\u0434\u043a\u043e\u0441\u0442\u0456 \u0440\u0443\u0445\u0443 \u043a\u0443\u0440\u0441\u043e\u0440\u0430 \u0442\u0430\u0447\u043f\u0430\u0434\u0430 \u043f\u043e \u0435\u043a\u0440\u0430\u043d\u0443",
        "\u0423\u0442\u0440\u0438\u043c\u0430\u043d\u043d\u044f \u2014 \u0444\u0443\u043d\u043a\u0446\u0456\u044f \u0430\u0432\u0442\u043e",
        "\u0423\u0442\u0440\u0438\u043c\u0443\u0439\u0442\u0435 \u043a\u043b\u0430\u0432\u0456\u0448\u0443, \u0449\u043e \u0432\u0456\u0434\u043a\u0440\u0438\u0432\u0430\u0454 CarPlay, \u0449\u043e\u0431 \u0432\u0438\u043a\u043b\u0438\u043a\u0430\u0442\u0438 \u0457\u0457 \u0444\u0443\u043d\u043a\u0446\u0456\u044e \u0430\u0432\u0442\u043e\u043c\u043e\u0431\u0456\u043b\u044f",
        "\u041a\u043b\u0430\u0432\u0456\u0448\u0430 BACK",
        "\u041a\u043b\u0430\u0432\u0456\u0448\u0430 NAV",
        "\u041a\u043b\u0430\u0432\u0456\u0448\u0430 MEDIA",
        "\u041a\u043b\u0430\u0432\u0456\u0448\u0430 TEL",
        "\u041a\u043b\u0430\u0432\u0456\u0448\u0430 RADIO",
        "\u0415\u043a\u0440\u0430\u043d CarPlay \u0437\u0430 \u043a\u043e\u0440\u043e\u0442\u043a\u0438\u043c \u043d\u0430\u0442\u0438\u0441\u043a\u0430\u043d\u043d\u044f\u043c \u043d\u0430 \u0435\u043a\u0440\u0430\u043d\u0456 CarPlay (\u0412\u0438\u043c\u043a. = \u00ab\u041d\u0430\u0437\u0430\u0434\u00bb \u0443 CarPlay)",
        "\u0414\u043e\u0434\u043e\u043c\u0443 CarPlay",
        "\u041a\u0430\u0440\u0442\u0438",
        "\u041c\u0435\u0434\u0456\u0430\u043f\u0440\u043e\u0433\u0440\u0430\u043c\u0430",
        "\u0417\u0430\u0440\u0430\u0437 \u0433\u0440\u0430\u0454",
        "\u0422\u0435\u043b\u0435\u0444\u043e\u043d",
    ],
}
CM_OUR_LABELS = tuple(v[0] for v in CM_TEXTS.values())

def texts(loc, strs):
    levels = LEVELS.get(loc) or LEVELS.get(loc[:2]) or LEVELS["en"]
    surround = SURROUND_EXTRAS.get(loc) or SURROUND_EXTRAS.get(loc[:2]) or SURROUND_EXTRAS["en"]
    off = strs[OFF_SLOT] if len(strs) > OFF_SLOT and strs[OFF_SLOT] else "Off"
    # slot 1008: the "CarPlay settings" row of Sound, worded as the Connection manager entry it opens
    return [LABEL, off] + levels + surround + [cm_texts(loc)[0]]

def cm_texts(loc):
    base = CM_TEXTS.get(loc) or CM_TEXTS.get(loc[:2]) or CM_TEXTS["en"]
    extra = CM_TEXTS_EXTRA.get(loc) or CM_TEXTS_EXTRA.get(loc[:2]) or CM_TEXTS_EXTRA["en"]
    return list(base) + list(extra)

def zip_write_to(f, names, meta, raw):
    """ldzip.zip_write, streamed: the same bytes without building the archive in
    memory (the EU zip is 4.2 MB; the in-memory concat ran out of heap)."""
    central = []; off = 0
    for name in names:
        method, crc, usize = meta[name]; body = raw[name]; nm = name.encode("utf-8"); csize = len(body)
        lh = (b"PK\x03\x04" + struct.pack("<HHHHH", 20, 0, method, 0, 0)
              + struct.pack("<III", crc, csize, usize) + struct.pack("<HH", len(nm), 0) + nm)
        f.write(lh); f.write(body)
        central.append(b"PK\x01\x02" + struct.pack("<HHHHHH", 20, 20, 0, method, 0, 0)
                       + struct.pack("<III", crc, csize, usize)
                       + struct.pack("<HHHHH", len(nm), 0, 0, 0, 0)
                       + struct.pack("<II", 0, off) + nm)
        off += len(lh) + csize
    clen = 0
    for c in central:
        f.write(c); clen += len(c)
    f.write(b"PK\x05\x06" + struct.pack("<HH", 0, 0) + struct.pack("<HH", len(names), len(names))
            + struct.pack("<I", clen) + struct.pack("<I", off) + struct.pack("<H", 0))

def patch_table(n, loc, slot, want, our_labels, meta, raw, added_from=None, added_ok=(), trim_max=None):
    m = meta[n][0]
    strs, flags = ldzip.d_unpack(ldzip.inflate(raw[n]) if m == 8 else raw[n])
    if callable(want):
        want = want(loc, strs)
    have = strs[slot:slot + len(want)]
    end = slot + len(want)
    trim = trim_max is not None and len(strs) > end and len(strs) <= trim_max and have and have[0] in our_labels
    if have == want and not trim:
        return (0, 1, 0)
    # slots added to our block later (added_from..): an older install of ours left them empty,
    # so a text there that is not one of ours belongs to someone else
    foreign = added_from is not None and [t for t in have[added_from:] if t and t not in added_ok]
    if ((not have or have[0] not in our_labels) and [t for t in have if t]) or foreign:
        print("UpMix texts: %s slots %d.. hold other text %r - skipped" % (loc, slot, have))
        return (0, 0, 1)
    flags = bytearray(flags)
    while len(strs) < end:
        strs.append(""); flags.append(0)
    for k in range(len(want)):
        strs[slot + k] = want[k]; flags[slot + k] = 8
    if trim:
        strs = strs[:end]
        flags = flags[:end]
    d = ldzip.d_pack(strs, flags)
    raw[n] = d; meta[n] = (0, ldzip.crc32(d), len(d))
    return (1, 0, 0)

def patch(zp):
    try:
        import gc
    except ImportError:
        gc = None
    names, meta, raw = ldzip.zip_read(open(zp, "rb").read())
    pre_tone = "resources/%s/strings_" % SCREEN
    pre_cm   = "resources/%s/strings_" % CM_SCREEN
    added = present = taken = 0
    for n in names:
        if n.startswith(pre_tone) and n.endswith(".data"):
            loc = n[len(pre_tone):-len(".data")]
            a, p, t = patch_table(n, loc, SLOT, texts, OUR_LABELS, meta, raw, 8, CM_OUR_LABELS)
            added += a; present += p; taken += t
            if gc: gc.collect()
        elif n.startswith(pre_cm) and n.endswith(".data"):
            loc = n[len(pre_cm):-len(".data")]
            a, p, t = patch_table(n, loc, CM_SLOT, cm_texts(loc), CM_OUR_LABELS, meta, raw, trim_max=1555)
            added += a; present += p; taken += t
            if gc: gc.collect()
    if added + present + taken == 0:
        print("UpMix texts: no %s tables in %s" % (SCREEN, zp)); return 1
    if added:
        tmp = zp + ".carplay-new"
        f = open(tmp, "wb"); zip_write_to(f, names, meta, raw); f.close()
        os.rename(tmp, zp)
    print("UpMix texts: added to %d locale(s), already in %d, slots taken in %d" % (added, present, taken))
    return 1 if taken else 0

if __name__ == "__main__":
    sys.exit(patch(sys.argv[1]))
