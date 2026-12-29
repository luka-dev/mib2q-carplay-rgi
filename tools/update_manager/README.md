# Manual CarPlay mod update lab

This branch implements a local workflow for testing a manual update on a Mac. It also
adds an opt-in CarPlay Settings submenu to the Java patch. The Mac runs the controller,
the temporary phone receiver and a separate data-only executor. A separate
[native receiver and private transaction](../../update/README.md) targets QNX bench
tests with its own data format. No live mod installer is enabled. The shipping installer, firmware,
boot scripts, receiver policy, pairing store, amplifier and DSP are untouched.

## Try it

Use Python 3.11 or later, Homebrew OpenSSL 3 and, for QR codes, macOS Swift with
Core Image. No npm install, signing account, GitHub token or car connection is needed.
Run this from the repository root.

```sh
python3 -B tools/update_manager/server.py
```

Open http://127.0.0.1:8765/ in a browser. The upper page is a **Mac stand-in for the
MMI**. Both simulated cards and internal storage are directories on the Mac. Free
space belongs to the underlying host filesystems. The default private lab disappears
on Ctrl+C. For persistence, use `--lab /path/to/a/new-directory` and reuse the
same flag on later starts. Only use a dedicated directory. A second instance cannot
open the same lab. To choose another loopback port, use `--port 0` and read the URL
printed by the server.

1. For the phone path, select internal, SD1 or SD2 for temporary storage and choose
   **Open transfer**. Open the iPhone view in another tab. Click **Connect to MMI**.
   Compare the six digits on both screens and confirm on the MMI page.
2. Select **Use test sample**, then **Send to MMI**. The browser sends the original
   bytes with progress and a cancel action. Once received, the phone listener closes.
   Alternatively choose **From SD** on the first screen, open either card, then choose
   the sample in its root. The lab seeds the two cards once with identical inert data.
   Real navigation, rescue and update media are never mounted or scanned.
3. Choose **Check package**. Only this action starts package inspection. Review the
   version transition, then explicitly confirm installation and restart. The two
   switches simulate parking with stable power and a connected CarPlay session.
   Change a condition after inspection to invalidate the confirmation.
4. **Simulate MMI startup** starts another host process to check the written
   resource. The history shows the result separately from phone availability.
   **View on iPhone** creates a fresh read-only session. **Restore previous version**
   follows the same confirmation, guarded switch and startup flow. The SD source
   remains intact. Its original sample intentionally becomes stale after an update.
   The phone can request the second signed sample for the next transition.

For an optional physical phone test, specify `--phone-bind` followed by a private
IPv4 address assigned to the Mac. Use an isolated, trusted test network with inert
data only. Only the ephemeral phone page binds to that address. The MMI always binds
to loopback. Localhost QR codes are for the same computer. With the LAN option, open
the phone page via QR or enter the displayed address and PIN. Plain HTTP does not
protect against network observers or active modification.

## Components and trust boundaries

- [server.py](server.py) starts the lab. [transport.py](transport.py) keeps MMI,
  phone and optional Java control on separate listeners. Phone service is created only
  for a manual transfer or history request. One admission, five failed PIN attempts
  maximum, five minutes total, eight peers maximum, eight-second read timeout.
  Host and POST Origin must match. No cross-origin access to local state, external
  scripts, background release checks or automatic retries. The QR secret is in
  the fragment and removed from the phone address bar. No request logs.
- The [phone](web/phone.js) offers GitHub Releases only on **Check for updates**.
  It lists eligible release assets from the 30 most recent results and links only
  to matching downloads in the author's repository. Download to Files and select the
  ZIP. GitHub asset downloads cannot be assumed readable from a local page via
  JavaScript. Files from existing releases can be transported within the 16 MiB
  limit but fail verification. No code from any uploaded file runs.
- The [MMI view](web/mmi.js) and phone use [shared messages](web/messages.js)
  for English and Russian. Language follows the browser, with English fallback
  and manual switching. Server diagnostics and audit records stay in English.
  Static assets are read on request. Reload after editing. Reopening the phone
  tab needs a new session.
- [media.py](media.py) pins each slot using a directory descriptor. Card browsing
  sees only regular `install_*.zip` entries in the root. Refresh manually.
  Slot replacement, changed metadata or changed bytes invalidate the selection.
  Phone streaming uses 64 KiB chunks into an unlinked temporary file on the chosen
  volume. Offline SD is read only and needs internal space for a private snapshot.
  Closing descriptors releases temporary data. No wildcard deletion.
- [manager.py](manager.py) serializes actions, rejects stale confirmation and models
  the receiver, parking, power and suspension gates. No code here controls a real
  CarPlay process. [executor.py](executor.py) runs a short-lived child via an
  inherited socket pair and a private descriptor. It rechecks the approved plan
  and requests two fresh guard responses before switching. Both processes run
  as the same local user. OS privilege separation remains untested.
  See [the signed fixture and recovery contract](ENGINE.md).
- [ModUpdateMenu.java](../../java_patch/com/luka/carplay/connectivity/ModUpdateMenu.java)
  is gated by the exact value `export CARPLAY_UPDATE_MANAGER=1` in the existing environment
  file. Disabled by default. No privileged action is provided. It uses J9-compatible
  labels for 25 locale variants and a worker for asynchronous loopback I/O.
  It shows the address and PIN as text. The graphical QR renderer is Mac-only.
  For a host integration test, `--java` adds an explicit loopback endpoint on
  19872. Each request is one bounded ASCII line. `STATE` reads the screen.
  Other verbs carry its one-use nonce. A separate operation ID scopes Back to one visit. Responses are `key=value` lines followed
  by a blank line. The menu exposes switch actions only for a simulated executor.
  The lab expects the restart simulation from the Mac control page.

## Verify

```sh
cd tools/update_manager
python3 -B -m unittest -v test_engine test_manager
python3 -B check_browser.py
```

The second command uses two macOS WebKit views and a synthetic GitHub response.
It decodes the rendered QR, compares both PINs, sends an actual HTTP upload, drives
installation and checks the result. Optionally pass an existing directory to save
three screenshots without live codes. For the project's Java matrix run
`bash scripts/test_java_transports.sh` from the repository root with JDK 8 and
loopback available. Tests include the feature-off path and the original AppLinks menu.

[Hardware validation and integration work](BENCH.md) must precede an on-unit trial.
