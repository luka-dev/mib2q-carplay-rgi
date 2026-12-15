"""Build the EHCI boot image for an existing MU1316 kit."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import sqlite3
import subprocess
import tempfile
from zipfile import ZipFile

from .fixture import DEFAULT_KIT, HERE, PINS, checked, digest, validate


def docker(work, image, *args):
    cmd = ["docker", "run", "--rm", "--platform", "linux/amd64", "--network", "none"]
    if os.name == "posix" and os.uname().sysname != "Darwin":
        cmd.extend(["-u", f"{os.getuid()}:{os.getgid()}"])
    cmd.extend(["-v", f"{work}:/work", "-w", "/work", "--entrypoint", "sh", image, "-ec", *args])
    subprocess.run(cmd, check=True)


def video_runtime(work, toolchain):
    # MU1316 splits the stock videoCore dependencies across three stage 2 IFSes.
    groups = {
        "ifs_coreservices.img": ["lib/dll/dalconfig-mmx2-8064.so"],
        "ifs_coreservices2.img": ["lib/libservice_utils.so", "lib/libbmetrics.so",
                                  "lib/libdalcfg.so", "lib/libmmpm2_client_af.so"],
        "ifs_display.img": ["proc/boot/libdalsys.so", "proc/boot/libpmemext.so",
                            "proc/boot/libsmmu_client.so", "proc/boot/libpool.so"],
    }
    commands = ["mkdir -p lib/dll proc/boot", "dumpifs -x -f ifs_display.img ifs2.img"]
    mapping = []
    for image, members in groups.items():
        for member in members:
            commands.append(f"dumpifs -x -f {member} {image}")
            mapping.append(f"/lab/video/{Path(member).name}=/work/{member}")
    shutil.copyfile(HERE / "video_core.c", work / "video_core.c")
    commands.append("qcc -Vgcc_ntoarmv7le -Wall -Werror video_core.c -o video-core")
    docker(work, toolchain, " && ".join(commands))
    return mapping + ["[type=link] /lab/video/libdalconfig.so.1=dalconfig-mmx2-8064.so",
                      "[data=copy] /lab/video-core=/work/video-core"]


def enable_usb4_irq(startup):
    # Pinned ELF startup-virt: .rodata starts at 0xa5f8, the local "intrs"
    # symbol is at .rodata+0, and startup_intrinfo.num_vectors is its second
    # uint32_t. Keep the donor's linked CPU startup code intact.
    checked(startup, PINS["startup-virt"])
    with startup.open("r+b") as elf:
        elf.seek(0xa5fc)
        if int.from_bytes(elf.read(4), "little") != 160:
            raise ValueError("Unexpected BSP GIC vector count")
        elf.seek(0xa5fc)
        elf.write((32 + 256).to_bytes(4, "little"))


# Startup jobs get 60 s (stock 20 s): the emulated guest can be slow under host load.
LAB_STARTUP = """[
\t\t{"cmd":"init","app":"persistence","apprunmode":0,"ps_access":"PS_ACC_READ_WRITE","timeout":60000,"blocking":true},
\t\t{"cmd":"run","app":"persistence","timeout":60000,"blocking":false},
\t\t{"cmd":"init","app":"smartphone_integrator","apprunmode":0,"ps_access":"PS_ACC_READ","timeout":60000,"blocking":true},
\t\t{"cmd":"run","app":"smartphone_integrator","timeout":60000,"blocking":false}
\t]"""


def replace_array(text, key, value):
    """Replace the JSON array that follows "key" (the file has # comments, so not json)."""
    match = re.search(rf'"{re.escape(key)}"\s*:\s*\[', text)
    if not match:
        raise ValueError(f"no array {key}")
    open_at = match.end() - 1
    depth = 0
    for i in range(open_at, len(text)):
        depth += {"[": 1, "]": -1}.get(text[i], 0)
        if depth == 0:
            return text[:open_at] + value + text[i + 1:]
    raise ValueError(f"unterminated {key}")


def stock_si_service(work, extras, si_source):
    """Let the stock service manager start SI, as servicemgrmibhigh does in the car.

    Without OOC (the IOC) the manager waits for a startup mode that never comes,
    so dsistartup.json never runs and SI is never given init/run: started by hand
    it reports 'SM connect from IBundleLoader missed' and stays idle. Here the
    manager skips the OOC wait and runs a default startup list with only
    persistence and smartphone_integrator, and SI's process entry points at the
    patched binary, the lab SI configuration and the lab library paths.
    """
    config = work / "files/config"
    startup = (config / "dsistartup.json").read_text()
    if startup.count('"wait_for_ooc" : true,') != 1:
        raise ValueError("unexpected dsistartup.json")
    # Without OOC no startup mode arrives (the OOC timeout has no fallback).
    # default_startup_mode is read only when wait_for_ooc is false, and must be
    # the name of a list (RE: scratchpad/re-sm-startup.md).
    startup = startup.replace('"wait_for_ooc" : true,',
                              '"wait_for_ooc" : false,\n\t"default_startup_mode" : "on_startup_normal",')
    for mode in ("on_startup_normal", "on_startup_hb_production", "on_startup_download", "on_startup_lowpower"):
        startup = replace_array(startup, mode, LAB_STARTUP)
    (config / "dsistartup.json").write_text(startup)
    framework = (config / "framework.json").read_text()
    for old, new in (('"IPL_CONFIG_DIR_SMARTPHONE_INTEGRATOR":"/etc/eso/production",',
                      '"IPL_CONFIG_DIR_SMARTPHONE_INTEGRATOR":"/lab/si",'
                      '"LD_LIBRARY_PATH":"/lab/lib:/proc/boot:/mnt/app/eso/lib:/mnt/app/eso/lib/factories:'
                      '/mnt/app/armle/lib:/mnt/app/armle/lib/dll:/mnt/app/armle/usr/lib",'),
                     ('"USB_HOST_LIB_PATH":"/lib/libusbdi.so"', '"USB_HOST_LIB_PATH":"/proc/boot/libusbdi.so.2"')):
        if framework.count(old) != 1:
            raise ValueError("unexpected smartphone_integrator entry in framework.json")
        framework = framework.replace(old, new)
    (config / "framework.json").write_text(framework)
    # SI spawns dio_manager itself here; the kit's probe.sh must not start a
    # standalone one (it would hold the ISmartPhoneApp instance).
    probe = work / "files/lab/probe.sh"
    text = probe.read_text()
    start = 'LD_PRELOAD=/dev/shmem/libcarplay_hook.so /mnt/app/eso/bin/apps/dio_manager &\ndio=$!\n'
    check_from, check_to = '/lab/pidin -p "$dio" mem', 'echo MHI2Q_DIO_PRELOAD_PASS\n'
    if text.count(start) != 1 or text.count(check_from) != 1 or text.count(check_to) != 1:
        raise ValueError("unexpected probe.sh in the kit")
    i, j = text.index(check_from), text.index(check_to) + len(check_to)
    text = (text[:i] + "echo MHI2Q_DIO_OWNED_BY_SI\n" + text[j:]).replace(start, "")
    # Start the HMI only after SI has passed its service-manager handshake: on a
    # loaded host the HMI's GL frames stall the guest and SI misses it.
    if text.count("cd /ifs/jre/bin\n") < 1:
        raise ValueError("unexpected probe.sh in the kit")
    wait = ('n=0\nwhile test "$n" -lt 180 && ! test -e /dev/shmem/si-up; do /proc/boot/sleep 1; n=$((n + 1)); done\n'
            'echo MHI2Q_HMI_AFTER_SI\n')
    text = text.replace("cd /ifs/jre/bin\n", wait + "cd /ifs/jre/bin\n", 1)
    # DIO starts AirPlay only when the HMI calls DSICarPlay.startService, so the
    # connect step (wired.sh) waits for this flag.
    menu = "    exec /proc/boot/sh /lab/menu.sh\n"
    if text.count(menu) != 1:
        raise ValueError("unexpected probe.sh in the kit")
    probe.write_text(text.replace(menu, (
        '    /proc/boot/sh /lab/menu.sh 2>&1 | while IFS= read -r l; do print -r -- "$l"\n'
        '        case "$l" in *"HMI STARTUP FINISHED"*) : > /dev/shmem/hmi-up;; esac\n'
        '    done\n')))
    # The HMI starts its TerminalMode (CarPlay) bundles only when the Media domain
    # (id 3) reports 0x0D00; the lab runs no native media player, so it never
    # does and nobody calls DSICarplay.startService. The HMI reads an external
    # hmi_startup.json before its built-in one (lsd.jxe resource): use the built-in
    # one with only that dependency removed (linked over /mnt/app in wired.sh's links).
    jxe = (si_source.parents[4] / "ifs2/ifs_hmi/ifs/lsd.jxe").read_bytes()
    at = jxe.index(b'"build_configuration"')
    startup, _ = json.JSONDecoder().raw_decode(jxe[jxe.rindex(b"{", 0, at):].decode("utf-8", "replace"))
    terminal = [c for c in startup["components"] if c.get("name") == "TerminalMode"]
    if len(terminal) != 1 or terminal[0].get("dependencies") != [{"id": 3, "required_state": "0x0D00"}]:
        raise ValueError("unexpected TerminalMode entry in the HMI startup config")
    del terminal[0]["dependencies"]
    (work / "hmi_startup.json").write_text(json.dumps(startup, indent=2) + "\n")
    extras.append("[data=copy] /lab/hmi_startup.json=/work/hmi_startup.json")
    # menu.sh names the HMI's startup-config directory; point it at /lab, and log
    # the terminal-mode app (device control, DSI) that drives the CarPlay start.
    menu = work / "files/lab/menu.sh"
    text = menu.read_text()
    for old, new in (("-Dipl.config.dir.hmi_startup=/mnt/app/eso/hmi/lsd", "-Dipl.config.dir.hmi_startup=/lab"),
                     ("-DLOG=all=1,", "-DLOG=all=1,App.TerminalMode.Main=5,App.TerminalMode.State=5,"
                                      "App.TerminalMode.DSI=5,App.TerminalMode.HMI=5,App.TerminalMode.CommandList=5,")):
        if text.count(old) != 1:
            raise ValueError("unexpected menu.sh in the kit")
        text = text.replace(old, new)
    menu.write_text(text)
    # DIAG_COD/DIAG_ANP and the other RCC-owned partitions are mapped to the
    # "rcc" backend (asi.persistence to the RCC), which the lab does not have:
    # every read and the boot-time coding seed time out. Map them to the stock
    # default backend instead (the local persistence.sqlite).
    persistence = config / "persistence.json"
    text = persistence.read_text()
    if text.count('"backend": "rcc"') != 1:
        raise ValueError("unexpected persistence.json")
    persistence.write_text(text.replace('"backend": "rcc"', '"backend": "database"'))
    # startncm.sh (run by the OTG usblauncher the stock hub rule starts) calls
    # if_up, which the car has in /bin.
    extras.append("[type=link] /bin/if_up=/proc/boot/if_up")
    # framework.json starts SI as ./bin/apps/smartphone_integrator from /eso.
    extras.append("[data=copy] /eso/bin/apps/smartphone_integrator=/work/smartphone_integrator")
    # The kit has the comm persistence proxy but no factory link for
    # de.esolutions.fw.comm.persistence.IPersistenceA (id taken from lsd.jxe), so
    # SI's ConfigurationService cannot read its coding partitions. ASSUMED
    # mapping: same package as libpersistenceproxy.so; the car's link list is
    # not in the extracted firmware.
    extras.append("[type=link] /eso/lib/factories/lib_03171582-f255-4991-b8ae-83f90521c08b.so="
                  "/eso/lib/factories/libpersistenceproxy.so")
    # The car runs /eso/bin/traceserver with its backends; the kit only links
    # the client RemoteConnect plugin. SI's si_* commands are trace callbacks
    # that the server's CallbackBackend exposes under /dev/eso.
    plugins = si_source.parents[2] / "lib/tracingPlugins"
    for lib in sorted(plugins.glob("lib*.so")):
        target = "/mnt/app/eso/lib/tracingPlugins/" + lib.name
        extras.append(f"[type=link] /eso/lib/tracingPlugins/{lib.name}={target}")
        extras.append(f"[type=link] /eso/lib/tracingPlugins/{lib.name[3:-3]}={target}")


def unit_coding(storage):
    """VW_Coding (25 bytes) from the unit's sysetsrv storage1.raw, or None."""
    if not storage or not storage.is_file():
        return None
    found = set(re.findall(rb"VW_Coding=([0-9A-Fa-f]{50})\n", storage.read_bytes()))
    if len(found) != 1:
        raise ValueError("expected exactly one VW_Coding value in " + str(storage))
    return found.pop().decode().lower()


def build(bsp, kit, target, toolchain, mifs=None, ifs2=None, si_source=None, storage=None):
    validate(kit)
    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=target.parent) as tmp:
        work = Path(tmp)
        with ZipFile(bsp) as archive:
            for name, member in (("boot.build", "boot.build"), ("startup-virt", "guest/startup-virt"),
                                 ("libstartup.a", "guest/libstartup.a")):
                item = work / name
                item.write_bytes(archive.read("mhi2q-qemu/out/" + member))
                checked(item, PINS[name])
            wfd = work / "wfd_paravirt.c"
            wfd.write_bytes(archive.read("mhi2q-qemu/guest/wfd/wfd_paravirt.c"))
            checked(wfd, "bb29cb28d3f56b23095b2e4af3e80fe3bf8f2e85b575b4a30c7d84e2cac52607")
        subprocess.run(["patch", "-s", "-F", "0", "-p1", "-i", str(HERE / "engine/wfd-ports.patch")],
                       cwd=work, check=True)
        enable_usb4_irq(work / "startup-virt")
        shutil.copyfile(kit / "fast.ifs", work / "base.ifs")
        docker(work, toolchain, "dumpifs base.ifs > offsets")
        data = (work / "base.ifs").read_bytes()
        entries = {name: (int(offset, 16), int(size, 16)) for offset, size, name in re.findall(
            r"^\s*([0-9a-f]+)\s+([0-9a-f]+)\s+(\S+)$", (work / "offsets").read_text(), re.M)}
        header, body = (work / "boot.build").read_text().split("[+script] .script = {", 1)
        if mifs:
            checked(mifs, "fb27b4e0f7bf6cee3b4987a760bc57fa620ba154dfcd36f0c930138aff032bef")
            shutil.copyfile(mifs, work / "mifs.mbn")
            kernel = "proc/boot/procnto-smp-instr"
            docker(work, toolchain, f"mkdir -p proc/boot && dumpifs -x -f {kernel} mifs.mbn")
            checked(work / kernel, "2668b3694ab00e7bc746ef8de18af6f8c109f2bc9b923b82f2a9ece244c66475")
            donor = "/opt/qnx650/target/qnx6/armle-v7/boot/sys/procnto-smp"
            if header.count(donor) != 1:
                raise ValueError("Unexpected wired kernel boot recipe")
            header = header.replace(donor, "/work/" + kernel)
        mapping = body.split("\n}\n", 1)[1]

        def entry(guest):
            relative = guest.lstrip("/")
            offset, size = entries[relative]
            dest = work / "files" / relative
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(data[offset:offset + size])
            dest.chmod(0o755)
            return f"[data=copy] {guest}=/work/files/{relative}"

        mapping = re.sub(r"^(/[^=\s]+)=.+$", lambda m: entry(m[1]), mapping, flags=re.M)
        # The lab has no ESO traceserver, so the RemoteConnect trace clients of
        # smartphone_integrator and dio_manager print nothing. Send their traces
        # to the console (the serial log) at their stock channel levels.
        tracing = work / "files/config/tracing.json"
        if tracing.is_file():
            trace = json.loads(tracing.read_text())
            for client in ("smartphone_integrator", "dio_manager", "servicemgr"):
                entry_cfg = trace["client"][client]
                channels = dict(entry_cfg["levels"]["channel"])
                if client == "smartphone_integrator":
                    channels = {name: "debug" for name in channels}
                if client == "servicemgr":
                    channels.update({"MIB_SM": "info", "MIB_SM_Startup": "info", "FW_SM": "info",
                                     "FW_SM_CmdBlockExecution": "info", "FW_SM_UserCommand": "info"})
                # Keep RemoteConnect: SI's si_* callbacks are reached through it.
                entry_cfg["backends"]["ConsoleBackend"] = {"enabled": True, "levels": {
                    "channel": channels, "probe": {"*": "error"}}}
            # The service manager hosts the trace server; show its startup jobs.
            console = trace["server"]["default"]["backends"]["ConsoleBackend"]["levels"]["channel"]
            console.update({"MIB_SM": "info", "MIB_SM_Startup": "info", "MIB_SM_OOC": "info"})
            tracing.write_text(json.dumps(trace, indent=1) + "\n")
        extras = [entry("/proc/boot/shmphys4")]
        if mifs and ifs2 is None:
            stage1 = mifs.parent.parent.parent
            if stage1.name == "mifs-stage1":
                sibling = stage1.with_name("mifs-stage2") / mifs.parent.relative_to(stage1) / "ifs2.img"
                if sibling.is_file():
                    ifs2 = sibling
        if ifs2:
            checked(ifs2, "3d2bc0165c87495dd418855412acedbd251ce5eacaf03eee51bef43a063bbe63")
            shutil.copyfile(ifs2, work / "ifs2.img")
            docker(work, toolchain, "mkdir -p lib && dumpifs -x -f ifs_startup.img ifs2.img && "
                   "dumpifs -x -f ifs_coreservices.img ifs_startup.img && "
                   "dumpifs -x -f lib/libpmic_client.so ifs_coreservices.img && "
                   "dumpifs -x -f ifs_coreservices2.img ifs_startup.img && "
                   "dumpifs -x -f lib/libpmem_client.so ifs_coreservices2.img")
            checked(work / "lib/libpmic_client.so", "e6221f3af5137b3c5da46db30fdd1b88a6ec578dc11c4a70e59f9bcb1ebb053d")
            checked(work / "lib/libpmem_client.so", "6f0abd1863af2f4c3cc712df0fcdb2ad7ca0f5fe875ac2b385bd13eed4f6514b")
            extras.append("/proc/boot/libpmic_client.so=/work/lib/libpmic_client.so")
            extras.append("/proc/boot/libpmem_client.so=/work/lib/libpmem_client.so")
            if mifs:
                extras.extend(video_runtime(work, toolchain))
        extras.extend(entry("/" + n) for n in entries if n.startswith("lab/") and entries[n][1])
        extras += ["[type=link] /proc/boot/devu-ehci.so=/mnt/app/armle/lib/dll/devu-ehci.so",
                   "[type=link] /proc/boot/libusbdci.so.2=/mnt/app/armle/lib/libusbdci.so.2",
                   "/proc/boot/if_up=if_up",
                   "/lab/wired.sh=/work/wired.sh"]
        # fs-qnx6 also backs the three stock images. Give this disposable guest
        # its own formatted writable volume for framework databases and PID files.
        (work / "persist.build").write_text("[num_sectors=16384]\n[type=dir] var/fw\n[type=dir] ramdisk/var/run\n")
        docker(work, toolchain, "mkqnx6fsimg persist.build persist.img")
        # The stripped MU1316 Screen library exposes its runtime exports to the
        # guest loader. Link the optional probe with a build-only import library.
        probe = (HERE / "display_check.c").read_text()
        (work / "display_check.c").write_text(probe)
        shutil.copytree(HERE.parents[2] / "toolchain/qnx65-abi/include/screen", work / "screen")
        symbols = sorted(set(re.findall(r"\b(screen_\w+)\(", probe)))
        (work / "screen_imports.c").write_text("\n".join(f"void {name}(void) {{}}" for name in symbols))
        extras.append("[data=copy] /lab/display-check=/work/display-check")
        # Lab stand-in for the Qualcomm OMX AVC decoder the guest lacks; stock
        # dio_manager/libairplay run unmodified. Kept in its own directory so the
        # dio_manager child environment can put it first on the library path.
        # (/dev/media-con-ctrl and /dev/i2c8 come from stock mediaconnector over
        # the emulated MediaConnector hub, HFC bridge and MFi chip.)
        shutil.copyfile(HERE / "omx_shim.c", work / "omx_shim.c")
        shutil.copyfile(HERE / "airplay_log.c", work / "airplay_log.c")
        extras.append("[data=copy] /lab/omx/libOmxCore.so=/work/libOmxCore.so")
        # AltScreen (stream 111): the production renderer front end with the lab
        # sink, which decodes on the second stream of the in-QEMU H.264 device.
        shutil.copyfile(HERE / "alt_sink_vdec.c", work / "alt_sink_vdec.c")
        for name in ("altscreen_render", "common"):
            (work / name).mkdir()
            for source in sorted((HERE.parents[2] / name).glob("*.h")):
                shutil.copyfile(source, work / name / source.name)
        for name in ("main.c", "frame_io.c", "altctl.c"):
            shutil.copyfile(HERE.parents[2] / "altscreen_render" / name, work / "altscreen_render" / name)
        extras.append("[data=copy perms=0755] /lab/altscreen_render=/work/altscreen_render_lab")
        if si_source:
            # Stock SI gates CarPlay on runtime coding/FEC grants and on the run mode
            # reported by OOC (the IOC); the lab has no config/FEC manager and no
            # OOC. Open exactly those gates (RE: scratchpad/re-si-portfilter.md,
            # re-mediaconnector.md) so stock SI lists the phone, reaches PREPARED
            # and spawns dio_manager; nothing else in SI is changed.
            si = bytearray(si_source.read_bytes())
            # file offset = vaddr - 0x100000; original bytes are checked first.
            for off, original, new, why in (
                    (0x6925c, "50319fe5", "0100a0e31eff2fe1", "per-app coding grant @0x16925C -> granted"),
                    (0x69498, "043490e5", "0100a0e31eff2fe1", "per-app FEC grant @0x169498 -> granted"),
                    # SWaP status SI reports to the HMI (DSISmartphoneIntegration),
                    # built from the FEC states @0x170F00: the FEC service is MIBRoot
                    # on the RCC (asi.mmx fec proxy), absent here, so CarPlay's FEC
                    # never reads granted and the HMI's terminal mode waits for
                    # SWAPSTATUS_CARPLAY forever. Report the CarPlay bit (movne r0,#2).
                    (0x70f14, "0000a013", "0200a013", "SWaP status -> CarPlay licensed"),
                    # isMethodAllowedByCoding @0x1693C0 at device insertion: return 1
                    (0x69430, "f133d0e5", "0100a0e3ecffffea", "CarPlay coding at insertion -> allowed"),
                    # onEvent_deviceInserted @0x17B968 queues every insertion until OOC
                    # reports the production run mode; take the 'wait for the media
                    # connector type' branch instead (bne 0x17bcd4 -> b 0x17be54).
                    (0x7bc6c, "1800001a", "780000ea", "OOC production-mode gate -> media connector wait")):
                if si[off:off + 4].hex() != original:
                    raise ValueError(f"unexpected smartphone_integrator at {why}")
                si[off:off + len(new) // 2] = bytes.fromhex(new)
            (work / "smartphone_integrator").write_bytes(si)
            (work / "smartphone_integrator").chmod(0o755)
            # Same stock SI configuration, except that the dio_manager child it
            # spawns finds the lab OMX decoder before the hardware one.
            config = (si_source.parents[4] / "system/etc/eso/production/smartphone_integrator.json").read_text()
            stock_env = '"LD_LIBRARY_PATH=/mnt/app/root/lib-target:/eso/lib:/mnt/app/usr/lib:' \
                        '/mnt/app/armle/lib:/mnt/app/armle/lib/dll:/mnt/app/armle/usr/lib", ' \
                        '"IPL_CONFIG_DIR_DIO_MANAGER=/etc/eso/production"'
            if config.count(stock_env) != 1:
                raise ValueError("unexpected dio_manager child environment in smartphone_integrator.json")
            # The car's /eso/lib is /mnt/app/eso/lib; in the lab image /eso/lib holds
            # only a few files, so use the library path the lab's own dio_manager
            # uses (probe.sh), with the lab OMX decoder first.
            dio_path = ("/lab/omx:/lab/lib:/gpu:/proc/boot:/mnt/app/eso/hmi/graphics:/mnt/app/root/lib-target:"
                        "/mnt/app/eso/lib:/mnt/app/usr/lib:/mnt/app/armle/lib:/mnt/app/armle/lib/dll:"
                        "/mnt/app/armle/usr/lib:/mnt/app/armle/graphics")
            config = config.replace(stock_env, stock_env.replace(
                "LD_LIBRARY_PATH=/mnt/app/root/lib-target:/eso/lib:/mnt/app/usr/lib:/mnt/app/armle/lib:"
                "/mnt/app/armle/lib/dll:/mnt/app/armle/usr/lib", "LD_LIBRARY_PATH=" + dio_path))
            # dio_manager: startService (CDSICarplayImpl @0x16A7CC) waits for the
            # Bluetooth stack's interface list when the HMI's service configuration
            # carries no BT addresses, and starts the AirPlay server only from that
            # reply (@0x15BF40). The lab has no Bluetooth service, so the reply never
            # comes and DIO's 6 s session timer expires. Take startService's own
            # no-BT-list branch instead: startAirPlayCommPlugin(this, 0)
            # (ldr r0,[r4,#0xe8] @0x16A9C4 -> b 0x16A9E0). Nothing else changes.
            dio = bytearray((si_source.parent / "dio_manager").read_bytes())
            if dio[0x6a9c4:0x6a9c8].hex() != "e80094e5" or dio[0x6a9e0:0x6a9f0].hex() != \
                    "e80094e50010a0e39cb2ffebf6ffffea":
                raise ValueError("unexpected dio_manager")
            dio[0x6a9c4:0x6a9c8] = bytes.fromhex("050000ea")
            # The session window DIO opens at iAP2 connect (notifyiAP2DeviceConnected
            # @0x155930, movw r1,#6000 @0x155988) is sized for the hardware; in the
            # emulator the HMI's startService and libairplay's start alone take
            # longer than that. Give it 60 s (movw r1,#60000); the phone-side and
            # SI timeouts are unchanged.
            if dio[0x55988:0x5598c].hex() != "701701e3":
                raise ValueError("unexpected dio_manager session window")
            dio[0x55988:0x5598c] = bytes.fromhex("3c1aa0e3")
            (work / "dio_manager").write_bytes(dio)
            (work / "dio_manager").chmod(0o755)
            dio_launch = (
                "#!/proc/boot/sh\n"
                "export IPL_CONFIG_DIR_DIO_MANAGER=/lab/dio\n"
                "export ALTSCREEN_HANDLE_ALT=1\n"
                "export ALTSCREEN_ADVERT_DISPLAYS=1\n"
                "export IAP2_VEHICLE_STATUS=on\n"
                "export IAP2_VEHICLE_ENGINE=gasoline\n"
                "export IAP2_VEHICLE_SPEED=on\n"
                "export IAP2_PHONE_BATTERY=on\n"
                "export AUDIO_EXTERNAL_AMP=1\n"
                "export AUDIO_SPATIAL=1\n"
                "export AUDIO_SPATIAL_ATMOS=1\n"
                "export AUDIO_SPATIAL_ATMOS_MODE=passthrough\n"
                "export AUDIO_SPATIAL_CODEC_LIB=/dev/shmem/libcarplay_apac.so\n"
                "export AUDIO_SCENE_MASK_BLOB=/dev/shmem/scene_masknet_v2.bin\n"
                "export AUDIO_SCENE_VOC_BLOB=/dev/shmem/scene_masknet_v2.bin\n"
                "export AUDIO_UPMIX_PROFILE=clear_512\n"
                "export LD_PRELOAD=/dev/shmem/libcarplay_hook.so:/lab/dio/libairplay_log.so\n"
                'exec /lab/dio/bin/dio_manager "$@"\n'
            )
            (work / "dio_launch.sh").write_text(dio_launch)
            (work / "dio_launch.sh").chmod(0o755)
            extras.append("[data=copy perms=0755] /lab/dio/bin/dio_manager=/work/dio_manager")
            extras.append("[data=copy perms=0755] /lab/dio/dio_launch.sh=/work/dio_launch.sh")
            extras.append("[data=copy] /lab/dio/libairplay_log.so=/work/libairplay_log.so")
            # Patch stock dio_manager.json with the full hook iAP2 message set
            # (RGD 0x5200..0x5204, Vehicle 0xA100..0xA102, Telephony 0x4154..0x4171,
            # AppLinks 0xAD00..0xAD04, NMEA PASCD bit) so the lab mirrors custom.sh.
            dio_json_path = si_source.parents[4] / "system/etc/eso/production/dio_manager.json"
            dio_json = dio_json_path.read_text()
            want_sent = ("0x5000", "0x5002", "0xAE00", "0xAE02", "0xFFFB",
                         "0x4154", "0x4157", "0x415B", "0x415C", "0x415D",
                         "0x415F", "0x4160", "0x4170", "0x5200", "0x5203",
                         "0xA101", "0xAD00", "0xAD02", "0xAD03")
            want_recv = ("0x5001", "0xAE01", "0xFFFA", "0xFFFC", "0x4155",
                         "0x4158", "0x4171", "0x5201", "0x5202", "0x5204",
                         "0xA100", "0xA102", "0xAD01", "0xAD04")

            def _merge_ids(src, key, extra):
                pat = re.compile(rf'("{key}"\s*:\s*\[)([^\]]*)(\])')
                m = pat.search(src)
                if not m:
                    raise ValueError(f"missing {key} in dio_manager.json")
                cur = re.findall(r'"(0x[0-9A-Fa-f]+)"', m.group(2))
                seen = {x.lower() for x in cur}
                for item in extra:
                    if item.lower() not in seen:
                        cur.append(item)
                        seen.add(item.lower())
                rep = m.group(1) + ", ".join(f'"{x}"' for x in cur) + m.group(3)
                return src[:m.start()] + rep + src[m.end():]

            dio_json = _merge_ids(dio_json, "MessagesSentByAccessory", want_sent)
            dio_json = _merge_ids(dio_json, "MessagesReceivedFromDevice", want_recv)
            dio_json = re.sub(r'("nmea"\s*:\s*)"0x0003"', r'\1"0x000b"', dio_json, count=1)
            (work / "dio_manager.json").write_text(dio_json)
            extras.append("[data=copy] /lab/dio/dio_manager.json=/work/dio_manager.json")
            # Keep smartphone_integrator.json's envs line short (<512 B for
            # Harman libutil JSONParser.cxx) and let dio_launch.sh export the
            # hook/AltScreen/5.1.2/UpMix env vars before exec'ing dio_manager
            # (matching carplay_startup.sh in the car).
            env = '"IPL_CONFIG_DIR_DIO_MANAGER=/etc/eso/production"'
            if config.count(env) != 1:
                raise ValueError("unexpected dio_manager environment")
            config = config.replace(env, '"IPL_CONFIG_DIR_DIO_MANAGER=/lab/dio"')
            carplay = '"exec":"dio_manager",\n            "path":"/mnt/app/eso/bin/apps",'
            if config.count(carplay) != 1:
                raise ValueError("unexpected carplay process entry in smartphone_integrator.json")
            carplay_new = '"exec":"dio_launch.sh",\n            "path":"/lab/dio",'
            config = config.replace(carplay, carplay_new)
            # SI's start window for the CarPlay process is sized for the hardware
            # (10 s); the emulated dio_manager needs longer to report started.
            entry = config.index(carplay_new)
            window = '"startupTimeout":10000,'
            at = config.index(window, entry)
            config = config[:at] + '"startupTimeout":60000,' + config[at + len(window):]
            (work / "si-config.json").write_text(config)
            extras.append("[data=copy] /lab/si/smartphone_integrator.json=/work/si-config.json")
            stock_si_service(work, extras, si_source)
        shutil.copyfile(HERE / "wired.sh", work / "wired.sh")
        services = (HERE / "services.boot").read_text()
        if si_source:
            # Drop the pre-main() ctul/kp grafts from broker/servicemgr: dsistub.jar
            # already registers all 7 DSICar* + DSIKeyPanel services for j9, whereas
            # the grafts race broker/Agent bootstrap (~50% persistence boot deadlock
            # and a 40-54 s smartphone_integrator stall on passing boots).
            graft_preload = "LD_PRELOAD=/proc/boot/libslogf.so:/eso/lib/libkpgraft.so:/eso/lib/libctulgraft.so"
            if services.count(graft_preload) != 1:
                raise ValueError("unexpected LD_PRELOAD line in services.boot")
            services = services.replace(graft_preload, "LD_PRELOAD=/proc/boot/libslogf.so")
            # Coding for SI and the HMI, written into the kit's persistence.sqlite
            # (DIAG_COD/DIAG_ANP are mapped to it, see stock_si_service); the
            # boot-time dumb_persistence_writer blocks on that backend, so drop it.
            seed = "/proc/boot/dumb_persistence_writer --flush 28180695 1 "
            line = services[services.index(seed):].split("\n", 1)[0] + "\n"
            if services.count(seed) != 1:
                raise ValueError("unexpected coding seed in the boot script")
            services = services.replace(line, "")
            database = sqlite3.connect(work / "files/proc/boot/persistence.sqlite")
            with database:
                # The HMI starts TerminalMode only when SysConst CARPLAY (4237) is
                # set, i.e. DIAG_ANP key 100 byte 51 bit 0 (isAppleDIO). No unit
                # dump has this key (the RCC assembles it): use the HMI's own
                # default (CodingReader.readAdaptationData) with only that bit set,
                # as coding CarPlay does.
                # Padded with zeros to 71 bytes: SI marks its app coding complete
                # only when byte 70 exists (CConfigurationService::onAdaptationChanged
                # 0x19180C, size > 70), and the HMI reads up to byte 68.
                anp = bytes.fromhex("0000000000000100000000000004000000000400000000000000010000000000"
                                    "0004000000000000000000050000000000000001").ljust(71, b"\0")
                rows = [(28442848, 100, anp)]
                # DIAG_COD key 1: the unit's own long coding when its backup is
                # here (read at build time; the value stays out of this repository).
                coding = unit_coding(storage)
                if coding:
                    rows.append((28180695, 1, bytes.fromhex(coding)))
                database.execute('INSERT INTO "persistence-partitions" VALUES (?, ?, ?)',
                                 (28442848, 28442848, "DSI-unversioned"))
                for partition, key, value in rows:
                    if database.execute('SELECT count(*) FROM "persistence-data" WHERE partition=? AND key=?',
                                        (partition, key)).fetchone()[0] != 1:
                        raise ValueError(f"kit persistence.sqlite has no {partition}:{key}")
                    database.execute('UPDATE "persistence-data" SET value=? WHERE partition=? AND key=?',
                                     (value, partition, key))
            database.close()
        usb = "/proc/boot/io-usb -vvv -d ohci ioport=0x090d0000,irq=44 &"
        if services.count(usb) != 1:
            raise ValueError("unexpected MU1316 USB startup")
        services = services.replace(usb, "/proc/boot/io-usb -d ehci ioport=0x090d0000,irq=44,int_thresh=1 &")
        services = services.replace("sysbus-OHCI", "platform-EHCI")
        marker = 'display_msg "=== honest Adreno'
        offset = services.index(marker)
        services = services[:offset] + "/proc/boot/sh /lab/wired.sh\n" + services[offset:]
        start = services.index("/proc/boot/devb-ram ")
        end = services.index("/proc/boot/mkdir -p /mnt/persist/var/fw", start)
        ram = ("/proc/boot/devb-ram ram nodinit,address=0xd2200000,capacity=16384 blk cache=512k,noatime &\n"
               "waitfor /dev/hd0 10\n/proc/boot/mount4 -t qnx6 -o sync=none /dev/hd0 /mnt/persist\n")
        services = services[:start] + ram + services[end:]
        services = services.replace("(qnx4 ramdisk)", "(QNX6 in guest RAM)")
        script = (HERE / "console.boot").read_text() + (HERE / "mount.boot").read_text() + services
        links = ("procmgr_symlink /mnt/app/armle /armle\n"
                 "procmgr_symlink /mnt/persist/ramdisk /ramdisk\n"
                 "procmgr_symlink /mnt/persist/ramdisk/var/run /var/run\n"
                 "procmgr_symlink /mnt/system/etc /etc\n"
                 "IPL_CONFIG_DIR_SMARTPHONE-VERSIONS=/config\n")
        if si_source:
            # SI now comes from the service manager's startup list and waits only
            # 20 s for /dev/media-con-ctrl; give it the run-time paths and start
            # PPS, usblauncher and mediaconnector alongside the manager, as
            # startup.sh does in the car.
            launch = "/proc/boot/eso_launch\n"
            if script.count(launch) != 1:
                raise ValueError("unexpected service manager launch in the boot script")
            script = script.replace(launch, links + "/proc/boot/sh /lab/wired.sh services &\n" + launch)
            script += "/proc/boot/sh /lab/probe.sh menu\n"
        else:
            script += links + "/proc/boot/sh /lab/wired.sh services &\n/proc/boot/sh /lab/probe.sh menu\n"
        (work / "wired.build").write_text(header + "[+script] .script = {\n" + script + "}\n" +
                                          mapping + "\n" + "\n".join(extras) + "\n")
        shutil.copytree(HERE.parents[2] / "toolchain/qnx65-abi/include/OMX", work / "OMX")
        docker(work, toolchain,
               "qcc -Vgcc_ntoarmv7le -shared -fPIC -Wl,-soname,libscreen.so.1 -o libscreen.so screen_imports.c && "
               "qcc -Vgcc_ntoarmv7le -std=gnu99 -Wall -Werror -O2 -I. -c display_check.c -o display_check.o && "
               "qcc -Vgcc_ntoarmv7le display_check.o -Wl,/work/libscreen.so -o display-check && "
               "qcc -Vgcc_ntoarmv7le -std=gnu99 -Wall -Werror -O2 -fPIC -shared -IOMX "
               "-Wl,-soname,libOmxCore.so omx_shim.c -o libOmxCore.so && "
               "qcc -Vgcc_ntoarmv7le -std=gnu99 -Wall -O2 -fPIC -shared -Wl,-soname,libairplay_log.so "
               "-Wl,--unresolved-symbols=ignore-all airplay_log.c -o libairplay_log.so && "
               "qcc -Vgcc_ntoarmv7le -std=gnu99 -Wall -O2 -D__QNX__ -DPLATFORM_QNX -I. -Icommon "
               "altscreen_render/main.c altscreen_render/frame_io.c altscreen_render/altctl.c "
               "alt_sink_vdec.c -o altscreen_render_lab -lsocket -lm && "
               "qcc -Vgcc_ntoarmv7le -std=gnu99 -O2 -fPIC -shared -Wl,-soname,libopenwfd.so "
               "wfd_paravirt.c -o files/gpu/libopenwfd.so -lc && mkifs wired.build wired.ifs")
        image = work / "wired.ifs"
        fingerprint = digest(image)
        (work / "persist.img").replace(target.with_suffix(".persist.img"))
        image.replace(target)
        print(json.dumps({"image": str(target), "sha256": fingerprint}))


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bsp", required=True, type=Path)
    ap.add_argument("--mifs", type=Path, help="MU1316 MMX2QC mifs-stage1 mifs.mbn for the stock OTG runtime")
    ap.add_argument("--ifs2", type=Path, help="MU1316 mifs-stage2 ifs2.img for the OTG host driver (auto-detected beside stage 1)")
    ap.add_argument("--si-source", type=Path,
                    default=HERE.parents[4] / "Firmwares/HU/MHI2Q_US_AUG22_P5087_MU1316/extracted/app/eso/bin/apps/smartphone_integrator",
                    help="stock smartphone_integrator to patch (coding/FEC grant) and ship at /lab")
    ap.add_argument("--unit-storage", type=Path,
                    default=HERE.parents[4] / "Firmwares/HU/MU1316-MHI2Q_US_AUG22_P5087-JTB-07426.03.1811930398/MU1316-storage1.raw",
                    help="the unit's sysetsrv storage1.raw backup; its VW_Coding seeds DIAG_COD (stock SI image)")
    ap.add_argument("--kit", default=DEFAULT_KIT, type=Path)
    ap.add_argument("--out", type=Path, default=HERE.parents[2] / "build/mhi2q-lab/wired.ifs")
    ap.add_argument("--toolchain", default="qnx65-armv7-toolchain:latest")
    args = ap.parse_args()
    build(args.bsp, args.kit, args.out.resolve(), args.toolchain, args.mifs, args.ifs2,
          args.si_source if args.si_source and args.si_source.is_file() else None, args.unit_storage)
