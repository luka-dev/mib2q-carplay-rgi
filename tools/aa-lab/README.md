# aa-lab: fake Android Auto phone

Lab tool that plays the phone side of Android Auto against a head unit, mainly to read
what the head unit advertises (including a second, cluster display). Python 3 standard
library only; the `openssl` command is needed for the certificate.

Protocol facts come from [kamgurgul/mib2q-carplay](https://github.com/kamgurgul/mib2q-carplay)
(which credits wasimlhr and chopinwong01). GPL-3.0-or-later.

## Run

```sh
# Connect to a head unit GAL port and print its service discovery as JSON (stdout)
python3 tools/aa-lab/fake_phone.py --host 127.0.0.1 --port 5277

# Also send navigation messages and stream video to the cluster display
python3 tools/aa-lab/fake_phone.py --nav tools/aa-lab/nav_scenario.json \
    --video clip.h264 --display cluster --fps 30

# Wireless bootstrap (phone side), over TCP or Bluetooth RFCOMM
python3 tools/aa-lab/wireless_bootstrap.py --tcp 127.0.0.1:5000
python3 tools/aa-lab/wireless_bootstrap.py --rfcomm 00:11:22:33:44:55 --channel 1

# Tests
python3 -m unittest tests/test_aa_lab.py
```

`--listen` waits for the head unit to connect instead. `--video` takes an H.264 Annex-B
file; its resolution must match what the head unit asked for, as nothing is re-encoded.
`--fail drop-handshake|stall|truncate|refuse-version` injects one failure.

Scenario steps are `status` (unavailable, active, inactive, rerouting), `turn` or
`distance`, each with an optional `delay_ms` (up to 5000); see `nav_scenario.json`.

## Limits

- No Google certificates or keys are shipped. The certificate is self-signed and
  generated at run time, so a stock receiver may refuse it.
- It does not prove behaviour on a real head unit or phone. The tests run against
  `reference_hu.py`, which shares the same codec.
- Parts of the protocol are not in the reference code: frame header, most control
  message ids, several media ids and protobuf fields. They are marked `ASSUMPTION` in
  `fake_phone.py`. Check those first if a head unit rejects the session.
- No audio, input, sensors or SDP lookup. Navigation is sent before video, not alongside.
- The head unit's certificate is not checked.
