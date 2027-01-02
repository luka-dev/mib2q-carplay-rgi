# Manual update bench checklist for Luka

Use a recoverable, isolated MMX bench with an independently verified restoration
route. No vehicle or bench result is claimed here. The first goal is to compare
the same harmless data through three routes. Stop if a step would require
changing the active system, firewall, installed policy or boot sequence.

## Before running a program

1. Confirm a supported non-CN reference build. Match the exact installed
   `/mnt/app/eso/hmi/lsd/jars/carplay_hook.jar`, `/mnt/app/root/hooks/maneuver_render`
   and `/mnt/app/root/hooks/flag_atlas.rgba` to trusted copies. A CN variant or
   a different set of filenames requires a separate profile. No automatic detection
   of a supported train, region or OTA release is available.
2. Follow the [build notes](README.md). Check the QNX interpreter, architecture,
   dependencies, stack budget and runtime symbols against the target. On the host
   use `python3 -B update/bench.py REFERENCE NEW_DIRECTORY`. REFERENCE contains
   the three trusted files above by basename. Record the four printed digests.
   This produces an ephemeral public key, a private exercise directory and a
   synthetic `install_atlas_fixture.zip`. It discards the signing key. Keep this
   fixture separate from normal SD installers. Never feed it into M.I.B.
3. Identify an approved non-root account with a nonzero group and **no write
   access to the working mod**. Verify that every parent is trusted. The proposed
   directory is `/mnt/persist/carplay-update-bench`. It must be new, owned by that
   account, mode 0700, with no links, redirects or other writers. The probe needs
   only the public key and five web files from `private/`. Only the shadow test
   requires the private copy of the atlas. Do not copy the JAR, renderer or any
   test key into a working mod. If the account, filesystem or ownership model is
   unavailable, report the constraint and stop.
4. Use a bench image with the menu already available. Check feature-off behavior
   first. No additional phone or control listener should be present. No automatic
   media scan, network check, download, install, reboot or repair is requested
   by the menu. For the enabled test, use `CARPLAY_UPDATE_MANAGER=1` through the
   existing configuration mechanism. This flag does not launch a process.
5. Check the trusted local process boundary, entropy source, loopback and network
   isolation. Control port 19872 is restricted to loopback but local clients are
   not authenticated. HTTP is plaintext. Do not expose either service to untrusted
   devices. Use only disposable test media and inert fixture contents.

## A. Receive and inspect

Start `probe serve` manually in the foreground. Expect only `PORT=19872`.
An early exit or absent phone button is a diagnostic result. Do not relax permissions
or network rules to force a pass.

| Test | Expected evidence |
| --- | --- |
| Menu | Open and leave, return, rotate, change language, test both screen sizes. Check focus, no duplicate action, no regression with feature off. Record J9 exceptions and time to first state. |
| SD1 and SD2 | Put the fixture in the root of each clean test card. Try both insertion orders and a read-only card. Confirm slot number and mount callbacks, then choose the file manually. Repeat with removal, same-name replacement and reinsertion after selection and after checking. Record any missing callback or stale consent. |
| Phone | Record the actual uap0 address and interface index privately. With CarPlay active, open a transfer manually. In Safari enter the displayed address, enter the six digits and approve matching codes at the MMI. Confirm refusal before approval and closure on Back, timeout and a second phone. |
| Catalog | Observe mobile Internet availability with this Wi-Fi route. Only an explicit tap should query GitHub. Test Files selection, loss of Internet and denial of local access separately. Existing release ZIPs must fail verification. Do not use them as a switch test. |
| Storage | Send the same fixture once to internal staging and once to each writable card. Compare the locally returned `filesize` and `sha256` after CHECK with the host record. No package extraction. Expect a verified transition with installation blocked. Offline cards must be byte-identical afterwards. |
| Limits | Verify rejection above 16 MiB, insufficient reserve, a full target volume, an unsupported anonymous file, broken upload, sleep, AP change and SD removal. Check that the selected store never silently changes. A cleanup warning requires inspection before another attempt. |
| Coexistence | Record audio, calls, native controls, both screens, navigation and Wi-Fi stability. Only with separately approved bench procedures, compare a controlled CarPlay disconnect. Record whether the AP survives and the phone reconnects under its original policy. |

The full digest is available in the local STATE reply after CHECK. Do not record
the full reply. Store only phase, size, digest and error category. Never share
addresses, PINs, session values, unique device identifiers or raw logs. Stop the
process and check that all ports and temporary descriptors are closed.

## B. Private transaction only

Do this separately after A passes, with a reliable power source, an approved
scratch volume and independent recovery. The private resource is invisible to
the running renderer. This experiment exercises the filesystem and controller.

1. Check `fsync` on files and directories, exclusive creation, rename, locking,
   available blocks, ownership and absence of unexpected aliases. Provision the
   separate `private/flag_atlas.rgba` with mode 0600. Record baseline and free space.
   The original, previous backup, new backup and stage can coexist, each 917,504
   bytes. Include journals, metadata, space reserves and any phone upload.
2. Enroll once with `shadow init SOURCE_SHA256`, using the independently verified
   digest. Start `shadow serve`. The menu must show a lab warning. Repeat A.
   Stop after CHECK to verify nothing changed. Cancel and restart the operation.
3. Confirm installation explicitly at the MMI. Observe any delay, entitlement
   or filesystem error. Verify the private target and backup independently.
   No automatic reboot occurs. A restart-pending state must survive process exit.
   A fresh instance must never retry the switch. Distinguish cancellation accepted
   before the last guard from a switch already in progress.
4. Stop the service. Only after independently confirming the private target,
   run `shadow ack TARGET_SHA256` as a separate process. This models a startup
   acknowledgement. It cannot certify a real reboot or display. Start the service
   again, check history, share it through a fresh read-only phone session, close
   the session and perform a separately confirmed rollback. Verify the original
   digest before `shadow ack SOURCE_SHA256`. Check the retained files and history.
5. On a disposable test copy exercise interruption during preparation, before and
   after the switch, at acknowledgement and during rollback. Check every journal
   state without media present. Record time, file and directory durability, peak
   RAM, descriptor count and free blocks. Stop on unclassified data. Restore using
   independently known test material, never by blindly re-enrolling.
6. Stop both programs. Compare the three working files and settings with baseline.
   Remove only verified test-owned material under the bench procedure. Leave the
   feature disabled. Repeat reconnect, calls, music, USB policy, both displays,
   Apple Maps, Google Maps and other supported navigation apps.

## Decisions and code still required for real releases

- Specify the official inventory, supported build combinations, publication key
  and rotation process. Decide which updates remain SD-only. A real release
  contains multiple coupled files. It cannot use this single-file transaction.
- Establish authenticated local control, an isolated receiver and a separate
  narrowly authorized executor, protected phone transport, initial provisioning
  and a trusted startup path with sufficient measured capacity.
- Establish affirmative, fresh power and vehicle-state checks and acknowledged
  exclusion of active, queued, wired and wireless SI launches. A quiet receiver,
  a successful stop request or a running engine cannot establish those conditions.
- Provide atomic multi-file activation, offline recovery before consumers start,
  an approved restart path and independent health evidence from the running mod.
  A manual acknowledgement of a private data file cannot be used for production.

The [wider release checklist](../tools/update_manager/BENCH.md) covers these
separate integration decisions. A successful shadow exercise does not enable them.
