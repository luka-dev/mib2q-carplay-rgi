# Speaker Reference

*One place to look up every loudspeaker of the B&O 3D system before making a claim about it: where it sits and where it points, what it can play, which amplifier circuit drives it, and which of our six channels reaches it. Written after two rounds of upmix work reasoned from a wrong picture of the rear doors.*

---

## How to use this page

- Look here **before** writing that a speaker "cannot play" a band, is "behind" something, or "is not fed".
- Every figure carries its source. The three sources do not have the same weight:

| Tag | Source | Weight |
|---|---|---|
| `[car]` | Audi documents for this car line: Current Flow Diagram No. 45, the J525 connector page, the repair manual's fitting locations, ODIS channel labels. See [J525 Wiring and Speakers](J525_WIRING_AND_SPEAKERS.md) | proven for the A5/S5 Sportback |
| `[owner]` | What the owner says about his own car (S5 Sportback MY2018, PR 9VS) | first-hand; outranks the workbook and any model |
| `[wb]` | Bobby Kinstle's workbook [B9 S4 B&O speaker data.xlsx](../sources/B9%20S4%20B%26O%20speaker%20data.xlsx): microphone sweeps and teardown notes on a **B9 S4 saloon**, partly modified | evidence of what a driver can play; never filter coefficients |
| `[amp]` | The static reverse engineering of the amplifier (the A path of profile 0 / bank 1 in `tools/soundamp-virtual-cabin/`) | a model; the live state in the car is not measured |

- When two sources disagree, the table says so. Do not pick the convenient one.

## The saloon and the Sportback

The workbook describes the A4/S4 **saloon**. The owner's car is the **A5/S5 Sportback**. Per the owner the two are almost the same; what differs is everything the saloon mounts on its rear parcel shelf, which the Sportback does not have:

| | Saloon `[wb]` | Sportback `[car]` |
|---|---|---|
| Subwoofer R211 | 10" on the rear deck, two 8 Ω coils, 30–90 Hz ("audible to 25, rolls off under 40") | in the boot (repair manual items 6/8, part `8W9 035 382 C`); the workbook's "Spare tire subwoofer" sheet describes a 6.5" two-coil driver in an 8 l bass-reflex box tuned to 49 Hz, 53–90 Hz in that box. Which enclosure this car has was not inspected |
| Effect ("surround") speakers R209/R210 | two 4" full-range drivers on the rear deck, 120–5000 Hz, "same as door midrange" | in the C-pillar trim (repair manual item 11, part `8W8 035 454`) |
| Everything else | doors, A-pillars, dash, centre | the same driver set and the same 16 amplifier circuits |

The amplifier model's figures for the sub and the effect circuits (pass bands, limiter thresholds) come from this car's amplifier dataset, not from the saloon.

## The 19 drivers

Positions: [Sportback fitting locations](../sources/papers/sportback-speaker-layout.png) `[car]`; the workbook's first sheet has a cutaway of the saloon with the same door, pillar and dash positions.

| Driver | Where it sits, where it points | Size, impedance | What it plays | Circuit (T38 pins) |
|---|---|---|---|---|
| **R21 / R23** front door woofer L / R | low in the front doors, rear-firing `[wb]` | 4×6", 8 Ω, 100 W `[wb]` | 58–260 Hz measured; the amplifier drives the channel down to 44–45 Hz `[wb]`. Amplifier: HP 62 / LP 240 Hz `[car]` | own circuit each (7,8 / 9,10) |
| **R103 / R104** front door mid L / R | front doors `[car]` | 4", 4 Ω, 20 W `[wb]` | 150–4500 Hz `[wb]` | shares a circuit with the lower A-pillar tweeter (11,12 / 13,14) |
| **R20 / R22** front tweeter L / R | lower A-pillar `[car]` | 1" dome, 4 Ω, 20 W, filter capacitor `[wb]` | **conflict in the workbook:** 2000–12000 Hz on the overview sheet, "play from 8 kHz to 12.5 kHz and are terrible" on the dash sheet | with the door mid, wired in parallel `[wb]` |
| **R220 / R221** upper A-pillar tweeter L / R ("treble 2") | upper A-pillar, on top of the curtain airbag `[wb]` | 1.25", 4 Ω, 20 W `[wb]` | 2000–7000 Hz; **only with the 3D effect on** `[wb]` | own circuit each (23,31 / 24,32) |
| **R276 / R277** dash-side mid L / R ("mid 2") | corners of the dashboard `[car]` | 2.5", 4 Ω, 20 W `[wb]` | 150–2000 Hz; **only with the 3D effect on** `[wb]` | own circuit each (25,33 / 26,34) |
| **R208** centre mid | middle of the dashboard `[car]` | 4", 4 Ω, 20 W, "same as door midrange" `[wb]` | measured together with the tweeter: 200–20000 Hz `[wb]` | own circuit (6,18) |
| **R219** centre tweeter | middle of the dashboard `[car]` | 1", 4 Ω, 20 W, **no** filter capacitor `[wb]` | "3K–20k ?" `[wb]`; the amplifier's own split to it is at 6 kHz `[car]` | own circuit (3,15), "dedicated channel" `[wb]` |
| **R15 / R17** rear door woofer L / R | low in the rear doors `[car]` | 5.25", 4 Ω, 40 W `[wb]` | 160–5000 Hz; "can't play bass notes" `[wb]`. Amplifier: HP family at 100 Hz `[car]` | shares a circuit with the rear door tweeter (4,5 / 16,17) |
| **R14 / R16** rear door tweeter L / R | **high in the rear door, at door-handle height, pointing forward: the left one at the driver's left ear, the right one at the front passenger's right ear** `[owner]`; the workbook's cutaway shows it beside the front seat backrest | 1" soft dome, 4 Ω, 20 W, filter capacitor; the same part as the front tweeter `[wb]`, same part family `[car]` | 2k–20K on the "Rear door" sheet `[wb]`; the overview sheet's cell for it is a broken `#REF!`. If it is the front tweeter's twin, the 8–12.5 kHz remark applies to it too | with the rear door woofer, wired in parallel |
| **R209 / R210** effect speaker L / R | Sportback: C-pillar trim `[car]`; saloon: rear deck `[wb]` | 4", 4 Ω, 20 W `[wb]` | 120–5000 Hz `[wb]`; amplifier pass band about 250 Hz–4 kHz `[amp]`. **No tweeter** | own circuit each (27,35 / 28,36) |
| **R211** subwoofer | Sportback: boot `[car]` | two 8 Ω coils, 50 W each `[wb]` | 30–90 Hz (saloon driver) or 53–90 Hz (spare-wheel box) `[wb]`; amplifier pass band about 34–63 Hz, −14.5 dB at 100 Hz `[amp]` | one circuit per coil (19,20 and 21,22) |

Nineteen drivers on sixteen circuits: the three pairs that share a circuit (front mid + tweeter, rear door woofer + tweeter, both sides) can never be driven apart.

## Who can play a band

Derived from the table above. "Yes" needs a driver whose band covers it **and** a circuit that feeds it.

| Band | Front L/R | Centre | Rear doors | Effect (C-pillar) | Sub | 3D set (only with 3D on) |
|---|---|---|---|---|---|---|
| 30–60 Hz | door woofers from about 45–58 Hz | no | no | no | **yes** | no |
| 60–160 Hz | **door woofers** | no | no (from 160 Hz) | no | to about 65–90 Hz | no |
| 160–250 Hz | door woofers to 260, mids from 150 | from 200 Hz | **yes** (woofer) | from about 250 Hz | no | dash mids from 150 |
| 250 Hz–2 kHz | **door mids** | **yes** | **yes** (woofer) | **yes** | no | dash mids to 2 kHz |
| 2–4.5 kHz | door mids, tweeters nominally | **yes** | **yes** (woofer; tweeter nominally) | **yes** | no | upper A-pillar tweeters from 2 kHz |
| 4.5–8 kHz | **tweeters only** (nominal; measured weak below 8 kHz) | **yes** | woofer to 5 kHz, then **tweeter only** (same caveat) | **no** | no | upper A-pillar to 7 kHz |
| 8–12.5 kHz | **tweeters** | **yes** | **tweeters** | **no** | no | no |
| above 12.5 kHz | tweeters nominally (to 20 kHz on paper, to 12.5 kHz measured) | to 20 kHz | tweeters nominally | **no** | no | no |

Three things follow, and each was got wrong at least once:

1. **The rear doors play the top.** They have tweeters, close to the front occupants. Only the effect speakers lack one.
2. **What we put in Ls/Rs goes to both rear circuits.** The amplifier sends it to the rear doors and to the effect speakers; above about 4.5 kHz only the door share is played.
3. **The top of every tweeter circuit is uncertain between about 2 and 8 kHz.** The same dome is listed as 2–12 kHz (or 2–20 kHz) and described as playing 8–12.5 kHz. Nobody measured this car.

## From our six channels to the circuits

`[amp]`, the model the cabin guard uses (`kInputMatrix` in `hook/audio/stereo_upmix.c`); limiter thresholds are fractions of full scale at the circuit, delays are the A path in samples at 48 kHz.

| Circuit | Fed by | Limiter threshold | Delay | Note |
|---|---|---|---|---|
| Front mid + tweeter | L (or R), a smaller share of C | 0.89 | 1786 / 1789 | +5.5 dB shelf near 8 kHz |
| Front door woofer | L (or R) below about 150 Hz | **0.59** | 1719 | +9.4 dB of gain in front of the tightest limiter of the full-range set; Audi TSB 2052251/4 concerns exactly these drivers and the sub on the S5 Sportback 2018–2019 |
| Centre mid | C, plus L + R at a lower weight | 0.89 | 1757 | the model shows a dip near 1 kHz in this path: not verified |
| Centre tweeter | C | 0.89 | 1774 | −8.8 dB of gain against the front tweeters' +3.8 dB: a top moved into C is played much quieter |
| Rear door (woofer + tweeter) | Ls (or Rs), plus L (or R) at about −3 dB at the input mixer | 0.81 | 2035, **5.2 ms after the front mids** | runs to 16 kHz, +3.5 dB near 8 kHz, a narrow +4.5 dB bump near 500 Hz |
| Effect speaker | Ls (or Rs), plus L (or R) | 0.95 | 1999 | +9 dB at the input mixer, −6 dB after it; pass band about 250 Hz–4 kHz |
| Subwoofer (both coils) | LFE, plus L + R below about 65 Hz | **0.50** | 1836, 2.4 ms after the front woofers | pass band about 34–63 Hz |
| Upper A-pillar + dash-side set | nothing of ours directly: the amplifier's own processor derives it from L, R, C when the MMI 3D effect is on | 0.89 | not known | silent with 3D off |

## What is not known

| Unknown | What would settle it |
|---|---|
| The real band of the tweeters (front and rear) between 2 and 8 kHz | a swept sine per circuit with a microphone close to the driver |
| Level at the driver's ears per driver (distance, aim, sensitivity, the cabin) | the probe-and-deconvolve measurement described in [Virtual Cabin and Amp RE](VIRTUAL_CABIN_AND_AMP_RE.md) |
| Which sub enclosure this car has and its real pass band | a look in the boot; a sweep on the sub circuits |
| Polarity of every driver | the sign of the first peak of each circuit's impulse response |
| The live state of the amplifier (3D processor, loudness EQ by volume, limiters) | the measurement in `build/upmix-ideas/REVIEW_global.md` section 1.4, or the amplifier's diagnostic data |
| How the rear door tweeter and the front tweeter compare in level for the driver | ask the owner; then measure |

## Rules

1. A claim about a driver's position, aim or band is checked against this page, and this page against its sources, before it reaches the owner or a design decision.
2. The workbook gives ranges, sizes and positions. It never gives filter coefficients, and its rectangular bands are not pass-band shapes.
3. The overview sheet of the workbook is a summary with at least one broken cell: read the per-driver sheet.
4. Where the owner and a document disagree about his car, the owner is right until a measurement says otherwise.
