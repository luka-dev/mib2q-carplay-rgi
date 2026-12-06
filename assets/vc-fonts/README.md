# VC 0379 fonts and symbols for SignPost and ETA

Verified on 2026-09-10 using `Firmwares/VC/AU_C1_AU491_0379_1310_prod_8S0906961AL_A4-A5-Q5_2018/extracted/`.
The audit was read-only and covered the original firmware. The Java changes described below came later and were built locally. The audit itself made no changes to the JAR or the vehicle.

**Symbols selected and implemented.** SignPost/Exit uses `‹…›`. U+25CC DOTTED CIRCLE `◌` replaces the `ETA` label. The compact view shows `◌ 37 min`, and the large view shows `◌ HH:MM [AM/PM] | 37 min`. U+20DD is a different, combining character. The Arabic, Japanese and Korean fonts contain `◌`. The five Audi faces lack it, and VC fallback for this symbol had yet to be verified. The `‹›` pair reserves 6 of the 96 UTF-8 bytes. The Java 1.4 JAR built successfully. RouteInfoPresentationTest passed all 1363 checks and RendererMapperDirectionTest passed. The navigation changes were pushed to the private repository in `50d911a`. A later full sync included these research materials at the user’s request. The new JAR was not deployed to the HU during this work.

## Previews and catalogs

- [SignPost and ETA options rendered with the VC font](previews/signpost-eta-options.png).
- Special characters in AudiTypeDisplayHigh-Normal, [page 1](previews/AudiTypeDisplayHigh-Normal-symbols-01.png) and [page 2](previews/AudiTypeDisplayHigh-Normal-symbols-02.png).
- [AudiTypeDisplayHigh-Normal.ttf](fonts/AudiTypeDisplayHigh-Normal.ttf).
- [Full Unicode-to-glyph-ID listing for this font](catalogs/AudiTypeDisplayHigh-Normal.txt).
- [Machine-readable font catalog](catalogs/AudiTypeDisplayHigh-Normal.json), including all cmap tables, the names and IDs of unmapped glyphs, and metadata.
- [Manifest](manifest.json) with source paths, SHA-256 hashes, font table offsets and candidate symbol coverage.
- `previews/` contains 48 PNGs covering all encoded characters in the five Audi fonts, with separate sheets for punctuation, symbols and private-use glyphs.
- `catalogs/` contains complete TXT and JSON listings for all nine outline fonts, including the language-specific fonts. In the TXT listings, Cyrillic glyphs are written as Unicode escapes alongside their English Unicode names.

The samples were rendered from the extracted TTFs with FreeType and Pillow, with system font fallback disabled. The VC widget can use a different layout, size, hinting or face from the PNG previews.

## Font inventory

The Unicode column counts entries in the best Unicode cmap. Multiple entries can share a visible glyph.

| File | Unicode | Private-use | Total glyphs |
| --- | ---: | ---: | ---: |
| AudiTypeDisplay-Normal.ttf | 674 | 16 | 691 |
| AudiTypeDisplay-Bold.ttf | 674 | 16 | 691 |
| AudiTypeDisplayHigh-Normal.ttf | 671 | 13 | 717 |
| AudiTypeDisplayHigh-Bold.ttf | 671 | 13 | 717 |
| AudiTypeDisplayHigh-Normal_08.ttf | 669 | 13 | 715 |
| LT_Univers440_88perc_Arabic.ttf | 854 | 38 | 867 |
| SourceHanSansJP-Regular.otf | 16697 | 0 | 17850 |
| SourceHanSansKR-Regular.otf | 22888 | 0 | 24737 |
| ZYHei_GB18030_c.ttf | 28522 | 25 | 34163 |

The outline fonts come from `stage2_fs/STAGE2.1/data/gtf/` or `stage2_fs/STAGE2.2/data/gtf/`, except for the `_08` variant in `stage3_fs/data/gem/fonts/`. The manifest records the exact source of each file.

The audit also extracted `arial.ftgz` and unpacked it to `fonts/arial.font` (165380 bytes). This bitmap format has a `FONT` header. The clock investigation below decoded its 557-code table and glyph image. Recovery and stage3 contain identical gzip copies.

## Symbols covered by all five Audi fonts

The five Audi fonts share 668 Unicode code points. Each option below has a direct cmap entry in all five and can be displayed without CJK fallback.

| Use | Example | Unicode | Notes |
| --- | --- | --- | --- |
| Simple brackets | `[Exit 12]` | U+005B / U+005D | The ASCII pair occupies 2 UTF-8 bytes |
| Compact brackets | `‹Exit 12›` | U+2039 / U+203A | Single angle quotation marks, 6 bytes per pair |
| More prominent brackets | `«Exit 12»` | U+00AB / U+00BB | Double angle quotation marks, 4 bytes per pair |
| Other brackets | `{Exit 12}` / `(Exit 12)` | ASCII | Direct coverage |
| Separator | `◆` / `◊` | U+25C6 / U+25CA | Filled diamond / outline lozenge |
| Approximate time | `≈ 37 min` | U+2248 | Approximately equal sign |
| Arrival time and duration | `≈ 22:42 \| 37 min` | U+2248 | Proposal for the large view; never implemented |
| Arrows | `← ↑ → ↓ ↖ ↗ ↘ ↙` | U+2190–2193, U+2196–2199 | Present in the fonts. The user had requested removal of the text arrow. |
| Other symbols | `… • · ► ◀ ▯ ▪` | See catalog | `►` is U+25BA. The similar `▶` is U+25B6. |

The user selected `‹…›` for SignPost/Exit and later `◌` for time. Both were implemented locally as described above. Earlier candidates included `◎` and `≈`.

CurrentPositionInfo has a 96-byte limit. Reserve the **UTF-8 byte length** of both brackets. The earlier 2-byte allowance fits ASCII `[]`; `‹›` requires 6 bytes. Check that truncation preserves complete code points and the closing bracket.

## Coverage limits and lookalikes

- None of the Unicode cmaps in the nine outline fonts contains a character with CLOCK, WATCH or HOURGLASS in its Unicode name. Missing examples include U+231A `⌚`, U+231B `⌛`, U+23F0–23F3 `⏰⏱⏲⏳` and the clock quadrants U+25F4–25F7. The UI can provide clock artwork separately, but text fields require mapped characters.
- The Audi fonts lack direct coverage for `⟦ ⟧`, `⟨ ⟩` and `⌈ ⌉`. The CJK fonts contain `【 】`, `「 」` and `『 』`. Their availability in the European navigation widget had yet to be confirmed.
- The Audi fonts lack U+223C `∼`. They do contain ASCII `~` and U+2248 `≈`.
- U+25CA `◊` is available. U+25C7 `◇` is a different character.
- In the Audi fonts, private-use U+F8FF has the glyph name `apple` and **renders as the four Audi rings**. The macOS system font may render an Apple logo at that code point. Use the PNG preview to see the Audi glyph.
- The standard AudiTypeDisplay faces use U+E000–U+E003 for special arrows. The High faces lack those arrows and use U+F000 as an internal marker. Other private-use glyphs include alternate digits and a paragraph sign. None of these represents a clock.
- A glyph without a cmap entry supplies no Unicode character to send over BAP. The JSON catalogs also preserve the names and IDs of these glyphs.

## Emoji-like symbols

[Pictograms rendered with the extracted fonts](previews/icon-candidates.png) and [their code points and glyph IDs](icon-candidates.json). The standalone preview generator is `render_icon_candidates.py`.

Both supplementary fonts, `SourceHanSansJP-Regular.otf` and `SourceHanSansKR-Regular.otf`, contain the following monochrome pictograms:

- Decorative symbols: `◉ ◎ ◈ ❖ ★ ☆`.
- Weather: `☀ ☁ ☂ ☃`.
- Telephone, pointers and music: `☎ ☏ ☜ ☞ ☝ ☟ ♪ ♫`.
- Other: `♥ ♡ ♠ ♣ ✓ ⚠ ➡ ⊙ ⊕ ◐ ◑ ❶ ❷ ❸`.

The five primary Audi faces lack all of these characters. To establish whether CurrentPositionInfo can use the supplementary fonts, test font selection and fallback on a physical VC. The Chinese ZYHei font also contains `★ ☆ ◎ ⊙ ⊕`.

Proposed test strings included `◈ Exit 12 ◈`, `❖ Exit 12 ❖` and `◉ 22:42`. They were not implemented. The last symbol is a visual marker without a standard ETA meaning. The Audi fonts directly support the rings at U+F8FF, but that symbol does not convey arrival time.

A targeted search found none of the following in any of the nine outline fonts: `⚑ ⚐ ⚓ ⚙ ⚡ ✈ ✉ ✦ ✧ ✪ ❯ ❮ ⌖ ⌂ ☺ ☻ ➜ ➤ 🏁 📍 🎯 🚗`. The clock symbols listed above were also absent. The macOS color emoji font can supply artwork when displaying these characters outside the VC.

## Search for a clock symbol

The diagnostic script was `clock_followup.py`. This check left Java, the JAR and the firmware unchanged.

1. All private-use glyphs in the Arabic and Chinese fonts were inspected. The Arabic sheet contains special symbols at U+E200–E202, followed by digits and diacritics. The Chinese sheet contains punctuation and written characters. Neither sheet contains a clock. [Arabic sheet](previews/LT_Univers440_88perc_Arabic-private-use.png) · [ZYHei sheet](previews/ZYHei_GB18030_c-private-use.png).
2. The Arial bitmap was decoded. At offset 0xC0, `GLYP` has a payload of 1118 = 4 + 557*2 bytes. The codes are sorted, unique little-endian uint16 values. At offset 0x227A, `RWFM` gives dimensions of 9206×34. At offset 0x22A6, `RWD4` contains 156502 = 9206*34/2 bytes, with two 4-bit pixels per byte, high nibble first. The six chunk records cover the entire file. The unpacked SHA-256 is `8308e59073430a99899f5d14bb8028a31fc3fe4c14295b2112391501e7a62273`. A visual inspection of the entire bitmap found empty rectangles in the private-use region and no clock. The first rows contain internal markings, preserved separately from the glyph artwork in the analysis. [557-code catalog](catalogs/arial-bitmap.json) · [Full bitmap](previews/arial-bitmap-all.png).
3. The UI atlas contains two stopwatch images. [Extracted images](previews/clock-images.png) · [Sources, SHA hashes, offsets and coordinates](clock-images.json).

| Resource | Atlas / UID | Size | Artwork |
| --- | --- | --- | --- |
| `lap_timer/intervalWatch.png` | full LA / 221 | 32×34 | Stopwatch with a highlighted sector |
| `lap_timer/stopwatch.png` | full LA / 223 | 32×34 | Stopwatch |
| `telltale/clock_gps.png` | early LA / 8 | 19×19 | Satellite dish, despite the resource name |
| `boardcomputer/clock_gps.png` | full LA / 483 | 21×19 | Satellite dish |

In the two examined `.atlas` files, the magic is `TC\0`, the count is at offset 43, and `BIN\0` starts at `47+count*8`. After its magic, BIN has a 32-byte header followed by count records in `<I4f2H>` format (UID, relative width and height, x and y, pixel width and height). All 9 entries in one atlas and all 517 in the other were checked. UV-derived sizes matched the pixel dimensions. LA pixels follow, at 2 bytes per pixel. The trailing data was outside the scope of the analysis. All four images were inspected visually and their dimensions and boundaries checked. This layout describes the two examined files.

**Clock artwork and text.** The search found no standard or private-use clock character. The two stopwatch icons are graphical resources. Atlas UID 223 has no established mapping to U+00DF or any other BAP code point. Sending the current CurrentPositionInfo string does not select an atlas sprite. Using an actual stopwatch image would require changes to the VC UI or its resources.

`◎` (U+25CE) depicts two concentric circles. JP, KR and ZYHei have cmap entries for it, while the Audi faces lack it. The user chose `◌` instead. All Audi faces directly support the `‹…›` brackets. The updated text was implemented locally after this investigation and still awaited physical verification at that point.

## Font lookup (.lur)

Eight Audi `.lur` files were copied to `lookup-resources/`. Their structures were checked in [lookup-ranges.json](lookup-ranges.json).

- The magic is `lur\0`.
- Starting at offset 4 are little-endian `uint16 version`, `uint32 font_slot_count` and `uint32 range_count`.
- Starting at offset 14, each 6-byte record contains `uint16 first`, `uint16 last` and `uint16 font_slot`.
- Ranges are inclusive, sorted and non-overlapping. Each file is exactly `14 + range_count * 6` bytes long. All slot IDs fall within the declared slot count.

This interpretation describes the file structure. Matching a numbered slot to a particular file or UI widget requires additional evidence.
In `AudiTypeDisplayHigh_Normal_EU_Arabic.lur`, quotation marks and `≈` map to slot 0, and the range containing U+23F1 maps to slot 3. A `.lur` range can extend beyond actual cmap coverage, so the lookup table alone cannot establish clock support.

## Reproducing the audit

Run `tools/vc_font_audit.py` from the repository root with fontTools and Pillow installed:

```sh
python3 tools/vc_font_audit.py \
  <workspace>/Firmwares/VC/AU_C1_AU491_0379_1310_prod_8S0906961AL_A4-A5-Q5_2018 \
  output/r2/vc-fonts-0379-20260910 --refresh
```

The r2 binary check confirmed sfnt/TrueType. For `AudiTypeDisplayHigh-Normal.ttf`, SHA-256 is `dc859c10b86b8629fbc1d426ecd2b7cade58a11deb2e015d17a23df8ca518c19`, cmap offset 2456, length 4314. The JSON catalog contains the other table offsets.

SHA-256 hashes of the ten copied resources matched their sources. All nine outline fonts were readable, all 48 PNGs passed integrity checks, and all eight .lur files passed structural checks. The main options sheet and the private-use sheets were inspected visually.

At the time of the audit, the HU was offline and the selected symbols still needed testing on a physical VC through the BAP text path. HUD coverage requires a separate check of its font or a live HUD test.
