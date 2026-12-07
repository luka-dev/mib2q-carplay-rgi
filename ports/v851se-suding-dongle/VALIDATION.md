# Validation — live on the Audi (2026-12-01)

The full chain was validated on the car after `sh install.sh` and a dongle
reboot. The iPhone was connected to the dongle's Wi-Fi, Maps was navigating,
and the map appeared in the Virtual Cockpit with no graphical bug. The centre
screen kept working.

## Evidence (`out/hook.log`)

Control SETUP / `/info`:

```
[hook] setup: control SETUP (features proposal)
[hook] setup: request streams=-1 control=1
[hook] setup: rc=0 control=1 had111=0 resp=0x1c0dae0
[hook] setup: response enabledFeatures += altScreen,viewAreas
[hook] info: extendedFeatures += altScreen,viewAreas
[hook] info: displays count=2
```

The iPhone then offered 111 and the hook added its data port:

```
[hook] setup: request streams=1 control=0
[hook] setup: phone offered 111 connID=…
[hook] setup: rc=0 control=0 had111=1 resp=0x1704a50
[hook] resp: added stream 111 dataPort=35677
[hook] setup: response streams=1
[hook] sink: listening
```

The car accepted the second SETUP (type 111, cluster UUID):

```
[hook] car: sending SETUP type 111 connid=...
[hook] car: SETUP response streams=1
[hook] car: cluster dataPort=6031
[hook] car: sem wait rc=0 replied=1 port=6031
[hook] car: connected port=6031
[hook] car: sessionAesKey <redacted>
[hook] car: cluster forward READY (fd=28)
```

The phone stream used **ChaCha20-Poly1305** (pair-verify present); the car side
used **AES-CTR** (the Audi sender session is non-HomeKit):

```
[hook] sink: iPhone connected (111)
[hook] sink: session=0x… pairVerify=0x… conn111=…
[hook] sink: ChaCha stream keys rc=0
[hook] sink: first frame opcode=1 len=40
[hook] sink: avcC config 40 bytes (car=ready)
[hook] sink: IDR after 0 video frames
[hook] sink: frames=300 pushed=284
...
[hook] sink: frames=8400 pushed=7948
[hook] sink: stream closed frames=8602 pushed=8140
```

`pushed`/`frames` ≈ 0.946 because the hook drops frames before the first IDR
(and any frame while the car context is not ready); once streaming, every
decrypted AU was forwarded.

Several reconnects were also exercised (multiple `control SETUP` /
`phone offered 111` sequences in the same log); the session recovered each
time and continued pushing frames.

## What this proves

1. the 1-byte libSdCarplay patch keeps the second display (`info: displays count=2`),
2. the control-SETUP `enabledFeatures` injection is the gate that makes iOS
   offer 111 (`phone offered 111`),
3. the self-opened listener is used by the phone (`sink: iPhone connected`),
4. the car accepts an independent second SETUP for the cluster
   (`car: cluster forward READY`, `dataPort=6031`),
5. ChaCha decryption of the phone stream and AES-CTR re-encryption for the car
   are correct (`IDR` found and ~8k frames pushed).

## Reproduce

```sh
cd hook_v2
sh install.sh        # on the dongle Wi-Fi
# reboot dongle, connect iPhone, navigate with Maps
sh verify.sh         # pulls out/hook.log
```
