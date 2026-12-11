"""Live dual-screen viewer & interactive controller for the thin MHI2Q CarPlay emulator.

Reads both 1024x480 Main Screen and 1440x542 AltScreen (Virtual Cockpit) at native
frame rate directly from QEMU's MHI2Q_LIVE_SHM file, injects MMI rotary/hard-key
events via virt-keypad (:2225 xTcpKeyPanel), direct single-touch HID and CarplayBus
AltScreen/audio commands via labctl, live GPS via vphone RPC, and plays CarPlay PCM
audio live via pw-cat / paplay.
"""
from __future__ import annotations

import argparse
import json
import math
import mmap
import os
from pathlib import Path
import shutil
import signal
import socket
import struct
import subprocess
import sys
import threading
import time

from .engine_build import LAB
from ..vphone import lab as vphone_lab

LIVE_MAGIC = 0x4D484932
LIVE_VERSION = 1
LIVE_MAIN_OFF = 0x00001000
LIVE_ALT_OFF = 0x00200000
LIVE_SIZE = 0x00500000
MAIN_W, MAIN_H = 1024, 480
ALT_W, ALT_H = 1440, 542
MAIN_BYTES = MAIN_W * MAIN_H * 4
ALT_BYTES = ALT_W * ALT_H * 4

AUDIO_MAGIC = 0x4150434D  # "APCM"

# Exact DSIStubActivator.java (:2225) key codes forwarded by kpsend from virt-keypad.
KEYPANEL = {
    "WHEEL": 1,         # updateKey2 keyId=16 (MMI rotary push for CarPlay)
    "MEDIA": 2,
    "NET": 3,
    "TEL": 4,
    "NAVI": 5,
    "INFO": 6,
    "CAR": 7,
    "SETUP": 8,
    "NW": 10,           # Top-left softkey
    "SW": 11,           # Bottom-left softkey
    "LT": 12,
    "NE": 13,
    "SE": 14,
    "RETURN": 15,       # Back (updateKey2 keyId=13)
    "GT": 16,
    "RADIO": 24,
    "POWER": 56,
    "JOY_PUSH": 100,    # KEY_JOYSTICK_M (keyId=23)
    "JOY_N": 101,
    "JOY_E": 103,
    "JOY_S": 105,
    "JOY_W": 107,
    "DRAWER_R": 246,    # Right selection drawer
    "DRAWER_L": 247,    # Left option drawer
    "PUSH_HMI": 248,    # HMI carousel select (injectHmiKey 17)
    "MENU": 249,        # Audi Home Menu (injectHmiKey 30)
    "WHEEL_CW": 250,    # Rotary CW (updateEncoder2 enc=16, +1)
    "WHEEL_CCW": 251,   # Rotary CCW (updateEncoder2 enc=16, -1)
}

# CarplayBus binary command types (hook/framework/bus_protocol.h).
BUS_FLAG_BINARY = 0x02
CMD_ALT_ZOOM = 0x0110
CMD_ALT_ZONE = 0x0111
CMD_ALT_RGI = 0x0116
CMD_UPMIX = 0x0119
CMD_SPATIAL = 0x011A
CMD_ALT_CFG = 0x011B


def parse_live_header(buf: bytes | memoryview) -> dict | None:
    if len(buf) < 44:
        return None
    fields = struct.unpack_from("<11I", buf, 0)
    magic, version, main_seq, main_w, main_h, scanout, alt_seq, alt_w, alt_h, alt_cw, alt_ch = fields
    if magic != LIVE_MAGIC or version != LIVE_VERSION:
        return None
    return {
        "main_seq": main_seq,
        "main_w": main_w,
        "main_h": main_h,
        "scanout_active": bool(scanout),
        "alt_seq": alt_seq,
        "alt_w": alt_w,
        "alt_h": alt_h,
        "alt_coded_w": alt_cw,
        "alt_coded_h": alt_ch,
    }


def encode_touch_packet(down: bool, x: int, y: int) -> bytes:
    x = max(0, min(MAIN_W - 1, int(x)))
    y = max(0, min(MAIN_H - 1, int(y)))
    payload = struct.pack("<BHH", 1 if down else 0, x, y)
    return struct.pack(">BBH", 0xA5, 1, len(payload)) + payload


def encode_knob_packet(buttons: int = 0, dx: int = 0, dy: int = 0, wheel: int = 0) -> bytes:
    payload = struct.pack("<Bbbb", buttons & 0xFF, dx, dy, wheel)
    return struct.pack(">BBH", 0xA5, 3, len(payload)) + payload


def encode_bus_packet(cmd_type: int, payload: bytes, flags: int = BUS_FLAG_BINARY) -> bytes:
    body = struct.pack(">HB", cmd_type, flags) + payload
    if len(body) > 512:
        raise ValueError("labctl bus payload too large")
    return struct.pack(">BBH", 0xA5, 2, len(body)) + body


def encode_alt_zoom(step: int) -> bytes:
    step = max(-8, min(8, int(step)))
    return encode_bus_packet(CMD_ALT_ZOOM, struct.pack("<b", step))


def encode_alt_zone(mode: int, duration_ms: int = 300) -> bytes:
    if mode not in (0, 1, 2):
        raise ValueError("zone mode must be 0 (full), 1 (sport), or 2 (classic)")
    return encode_bus_packet(CMD_ALT_ZONE, struct.pack("<BH", mode, duration_ms))


def encode_alt_rgi(enabled: bool) -> bytes:
    return encode_bus_packet(CMD_ALT_RGI, bytes([1 if enabled else 0]))


def encode_upmix(level: int) -> bytes:
    if level not in (0, 1, 2):
        raise ValueError("upmix level must be 0, 1, or 2")
    return encode_bus_packet(CMD_UPMIX, bytes([level]))


def encode_spatial(enabled: bool) -> bytes:
    return encode_bus_packet(CMD_SPATIAL, bytes([1 if enabled else 0]))


class B9TouchpadModel:
    """Host mirror of Audi B9 44 mm circular touchpad ballistics (PadGestures.java).

    Lets the interactive workbench exercise wake-only tap, 12-unit deadzone,
    0.55x..2.65x Apple Trackpad S-curve acceleration, 1-Euro smoothing, Tier 1
    iOS 26.6.2 Dock magnetism, physical knob click-and-drag, and instant rotary hide.
    """
    DEADZONE_PAD = 12.0
    V_LOW_UPS = 200.0
    V_HIGH_UPS = 2200.0
    GAIN_MIN = 0.55
    GAIN_MAX = 2.65
    GAIN_EXP = 1.15
    MAGNET_MAX_SPEED = 480.0
    IDLE_HIDE_S = 2.5

    def __init__(self, width: int = MAIN_W, height: int = MAIN_H, pad: int = 1024):
        self.width = width
        self.height = height
        self.pad = pad
        self.fx = width / 2.0
        self.fy = height / 2.0
        self.x = width // 2
        self.y = height // 2
        self.mag_x = self.x
        self.mag_y = self.y
        self.mag_w = 0
        self.mag_h = 0
        self.mag_active = False
        self.visible = False
        self.knob_held = False
        self.touching = False
        self.last_input = 0.0
        self._down_px = 0
        self._down_py = 0
        self._prev_px = 0
        self._prev_py = 0
        self._prev_t = 0.0
        self._moved = False
        self._filt_dx = 0.0
        self._filt_dy = 0.0
        self._filt_speed = 0.0
        self.bloom = 0.0
        self.turn_bloom = 0.0
        self.wake = 0.0
        self.dir_x = 1.0
        self.dir_y = 0.0
        self.dir2_x = -1.0
        self.dir2_y = 0.0
        self.color_idx = 0
        self.color2_idx = 1
        self.phase = 0.0
        self._vel_x = 0.0
        self._vel_y = 0.0
        self._last_anim_t = 0.0

    @staticmethod
    def _smoothstep(t: float) -> float:
        t = max(0.0, min(1.0, t))
        return t * t * (3.0 - 2.0 * t)

    def _gain(self, speed_ups: float) -> float:
        s = self._smoothstep((speed_ups - self.V_LOW_UPS) / (self.V_HIGH_UPS - self.V_LOW_UPS))
        return self.GAIN_MIN + (self.GAIN_MAX - self.GAIN_MIN) * (s ** self.GAIN_EXP)

    def _update_magnet(self) -> None:
        self.mag_active = False
        self.mag_x, self.mag_y = self.x, self.y
        self.mag_w = self.mag_h = 0
        if self.knob_held or self._filt_speed > self.MAGNET_MAX_SPEED:
            return
        dock_x = 52
        dock_half = 32
        if abs(self.x - dock_x) <= dock_half:
            best_y = None
            best_d = dock_half + 1
            for ty in (166, 240, 314, 427):
                d = abs(self.y - ty)
                if d <= dock_half and d < best_d:
                    best_d = d
                    best_y = ty
            if best_y is not None:
                dist = math.hypot(self.x - dock_x, self.y - best_y)
                norm = dist / float(dock_half)
                if norm <= 1.15:
                    pull = 0.62 * (1.0 - self._smoothstep(norm * 0.85))
                    self.mag_x = max(0, min(self.width - 1, int(round(self.x + (dock_x - self.x) * pull))))
                    self.mag_y = max(0, min(self.height - 1, int(round(self.y + (best_y - self.y) * pull))))
                    self.mag_w = 62
                    self.mag_h = 62
                    self.mag_active = True

    @property
    def cursor_xy(self) -> tuple[int, int]:
        return (self.mag_x, self.mag_y) if self.mag_active else (self.x, self.y)

    def pad_down(self, px: int, py: int, now: float) -> None:
        was_vis = self.visible
        self.visible = True
        if not was_vis:
            self.wake = 0.02
        self.touching = True
        self.last_input = now
        self._down_px = self._prev_px = px
        self._down_py = self._prev_py = py
        self._prev_t = now
        self._moved = False
        self._filt_dx = self._filt_dy = self._filt_speed = 0.0
        self._update_magnet()

    def pad_move(self, px: int, py: int, now: float) -> tuple[int, int]:
        self.visible = True
        self.last_input = now
        if not self._moved:
            if math.hypot(px - self._down_px, py - self._down_py) < self.DEADZONE_PAD:
                self._prev_px, self._prev_py, self._prev_t = px, py, now
                return self.cursor_xy
            self._moved = True
            self._prev_px, self._prev_py, self._prev_t = px, py, now
            return self.cursor_xy
        rdx = px - self._prev_px
        rdy = py - self._prev_py
        dt = max(0.005, min(0.100, now - self._prev_t if now > self._prev_t else 0.016))
        self._prev_px, self._prev_py, self._prev_t = px, py, now
        if rdx == 0 and rdy == 0:
            return self.cursor_xy
        inst_speed = math.hypot(rdx, rdy) / dt
        self._filt_speed = inst_speed if self._filt_speed <= 0.0 else (0.55 * inst_speed + 0.45 * self._filt_speed)
        cutoff = 8.0 + 0.025 * self._filt_speed
        tau = 1.0 / (2.0 * math.pi * cutoff)
        alpha = 1.0 / (1.0 + tau / dt)
        self._filt_dx = alpha * rdx + (1.0 - alpha) * self._filt_dx
        self._filt_dy = alpha * rdy + (1.0 - alpha) * self._filt_dy
        scale = (self.width / float(self.pad)) * self._gain(self._filt_speed)
        step_x = self._filt_dx * scale
        step_y = self._filt_dy * scale
        self.fx = max(0.0, min(self.width - 1.0, self.fx + step_x))
        self.fy = max(0.0, min(self.height - 1.0, self.fy + step_y))
        self._vel_x = 0.55 * (step_x / dt) + 0.45 * self._vel_x
        self._vel_y = 0.55 * (step_y / dt) + 0.45 * self._vel_y
        self.x = int(round(self.fx))
        self.y = int(round(self.fy))
        self._update_magnet()
        return self.cursor_xy

    def pad_up(self, now: float) -> None:
        self.touching = False
        self.last_input = now
        self._moved = False
        self._filt_speed = 0.0
        self._update_magnet()

    def knob_down(self, now: float) -> tuple[int, int] | None:
        if not self.visible:
            return None
        cx, cy = self.cursor_xy
        self.fx, self.fy = float(cx), float(cy)
        self.x, self.y = cx, cy
        self.knob_held = True
        self.last_input = now
        self._update_magnet()
        return (cx, cy)

    def knob_up(self, now: float) -> tuple[int, int] | None:
        if not self.knob_held:
            return None
        self.knob_held = False
        self.last_input = now
        self._update_magnet()
        return self.cursor_xy

    def rotary_hide(self) -> tuple[int, int] | None:
        was_held = self.knob_held
        self.visible = False
        self.knob_held = False
        self.touching = False
        return self.cursor_xy if was_held else None

    def tick_idle(self, now: float) -> bool:
        dirty = False
        dt = 0.016 if self._last_anim_t <= 0.0 else max(0.004, min(0.08, now - self._last_anim_t))
        self._last_anim_t = now
        if self.visible:
            if self.wake > 0.0:
                self.wake += dt * 3.85
                if self.wake >= 1.0:
                    self.wake = 0.0
                dirty = True
            decay = 1.0 - min(0.85, dt * 10.0)
            self._vel_x *= decay
            self._vel_y *= decay
            spd = math.hypot(self._vel_x, self._vel_y)
            target = 0.0 if (self.knob_held or self.mag_active) else self._smoothstep((spd - 50.0) / 770.0)
            if spd > 130.0:
                nx, ny = self._vel_x / spd, self._vel_y / spd
                if self.bloom > 0.30 and (nx * self.dir_x + ny * self.dir_y) < 0.70:
                    self.dir2_x, self.dir2_y = self.dir_x, self.dir_y
                    self.color2_idx = self.color_idx
                    self.turn_bloom = max(self.turn_bloom, self.bloom * 0.45)
                    self.color_idx = (self.color_idx + 1) & 3
                    self.dir_x, self.dir_y = nx, ny
                else:
                    sl = min(1.0, dt * 18.0)
                    rx = self.dir_x + (nx - self.dir_x) * sl
                    ry = self.dir_y + (ny - self.dir_y) * sl
                    rl = math.hypot(rx, ry)
                    if rl > 0.001:
                        self.dir_x, self.dir_y = rx / rl, ry / rl
            rate = 20.0 if target > self.bloom else 11.0
            prev = self.bloom
            self.bloom += (target - self.bloom) * min(1.0, dt * rate)
            if self.bloom < 0.012 and target < 0.012:
                self.bloom = 0.0
            if self.turn_bloom > 0.0:
                self.turn_bloom *= (1.0 - min(0.85, dt * 11.0))
                if self.turn_bloom < 0.015:
                    self.turn_bloom = 0.0
                dirty = True
            if self.bloom > 0.012 or self.turn_bloom > 0.012 or self.wake > 0.0:
                self.phase += dt * (4.5 + 5.0 * max(self.bloom, 1.0 - self.wake if self.wake > 0.0 else 0.0))
                dirty = True
            elif prev > 0.012:
                dirty = True
        if self.visible and not self.touching and not self.knob_held:
            if now - self.last_input >= self.IDLE_HIDE_S:
                self.visible = False
                self.bloom = 0.0
                return True
        return dirty


def parse_audio_header(data: bytes) -> tuple[int, int, int, int] | None:
    if len(data) < 16:
        return None
    magic, rate, channels, bits, length = struct.unpack("<IIHHI", data[:16])
    if magic != AUDIO_MAGIC or not rate or not channels or length > 65536:
        return None
    return rate, channels, bits, length


class UnixChannel:
    """Reconnecting non-fatal client for a QEMU server UNIX chardev socket."""

    def __init__(self, path: str | Path):
        self.path = Path(path)
        self._lock = threading.Lock()
        self._sock: socket.socket | None = None

    def send(self, data: bytes) -> bool:
        with self._lock:
            for _ in range(2):
                if self._sock is None:
                    if not self.path.exists():
                        return False
                    try:
                        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                        s.settimeout(0.5)
                        s.connect(str(self.path))
                        self._sock = s
                    except OSError:
                        self._sock = None
                        return False
                try:
                    self._sock.sendall(data)
                    return True
                except OSError:
                    self._close_locked()
            return False

    def _close_locked(self) -> None:
        if self._sock is not None:
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None

    def close(self) -> None:
        with self._lock:
            self._close_locked()


class LiveAudioPlayer:
    """Reads APCM frames from QEMU's audio chardev and plays PCM via pw-cat/paplay."""

    def __init__(self, sock_path: str | Path):
        self.path = Path(sock_path)
        self.muted = False
        self.running = True
        self.packets = 0
        self.rate = 0
        self.channels = 0
        self._proc: subprocess.Popen | None = None
        self._fmt: tuple[int, int] | None = None
        self._thread = threading.Thread(target=self._loop, daemon=True)
        self._thread.start()

    def _open_sink(self, rate: int, channels: int, bits: int = 16) -> None:
        if self._fmt == (rate, channels, bits) and self._proc and self._proc.poll() is None:
            return
        self._close_sink()
        pw = shutil.which("pw-cat")
        pa = shutil.which("paplay")
        pw_fmt = "s32" if bits == 32 else "s16"
        pa_fmt = "s32le" if bits == 32 else "s16le"
        if pw:
            cmd = [pw, "--playback", "--raw", f"--format={pw_fmt}",
                   f"--rate={rate}", f"--channels={channels}", "--latency=40ms", "-"]
        elif pa:
            cmd = [pa, "--raw", f"--format={pa_fmt}",
                   f"--rate={rate}", f"--channels={channels}"]
        else:
            return
        try:
            self._proc = subprocess.Popen(cmd, stdin=subprocess.PIPE,
                                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            self._fmt = (rate, channels, bits)
        except OSError:
            self._proc = None
            self._fmt = None

    def _close_sink(self) -> None:
        if self._proc is not None:
            try:
                if self._proc.stdin:
                    self._proc.stdin.close()
                self._proc.terminate()
                self._proc.wait(timeout=1)
            except Exception:
                try:
                    self._proc.kill()
                except Exception:
                    pass
            self._proc = None
            self._fmt = None

    def _recv_exact(self, sock: socket.socket, n: int) -> bytes | None:
        buf = bytearray()
        while len(buf) < n and self.running:
            try:
                chunk = sock.recv(n - len(buf))
            except socket.timeout:
                continue
            except OSError:
                return None
            if not chunk:
                return None
            buf.extend(chunk)
        return bytes(buf) if len(buf) == n else None

    def _loop(self) -> None:
        while self.running:
            if not self.path.exists():
                time.sleep(0.25)
                continue
            try:
                sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                sock.settimeout(0.5)
                sock.connect(str(self.path))
            except OSError:
                time.sleep(0.25)
                continue
            try:
                while self.running:
                    hdr = self._recv_exact(sock, 16)
                    if hdr is None:
                        break
                    parsed = parse_audio_header(hdr)
                    if parsed is None:
                        break
                    rate, channels, bits, length = parsed
                    pcm = self._recv_exact(sock, length)
                    if pcm is None:
                        break
                    self.packets += 1
                    self.rate = rate
                    self.channels = channels
                    if not self.muted:
                        self._open_sink(rate, channels, bits)
                        if self._proc and self._proc.stdin:
                            try:
                                self._proc.stdin.write(pcm)
                                self._proc.stdin.flush()
                            except OSError:
                                self._close_sink()
            finally:
                try:
                    sock.close()
                except OSError:
                    pass
                self._close_sink()

    def stop(self) -> None:
        self.running = False
        self._close_sink()


def run_gui(session: dict, child_proc: subprocess.Popen | None = None) -> int:
    from PyQt6.QtCore import Qt, QTimer
    from PyQt6.QtGui import QColor, QImage, QPainter, QPen, QPixmap
    from PyQt6.QtWidgets import (
        QApplication,
        QHBoxLayout,
        QLabel,
        QMainWindow,
        QPushButton,
        QVBoxLayout,
        QWidget,
    )

    keypad = UnixChannel(session["keypad_sock"])
    labctl = UnixChannel(session["labctl_sock"])
    audio = LiveAudioPlayer(session["audio_sock"])
    b9_pad = B9TouchpadModel()

    class B9TouchwheelWidget(QWidget):
        """Interactive 44 mm circular Audi B9 MMI touchwheel simulator."""

        def __init__(self, on_redraw):
            super().__init__()
            self.setFixedSize(210, 210)
            self._on_redraw = on_redraw
            self._finger_pt: tuple[float, float] | None = None
            self.setToolTip(
                "Audi B9 44mm Touchwheel:\n"
                "- Click/tap: wake cursor (no click, no drift)\n"
                "- Left-drag: Apple Trackpad ballistic cursor\n"
                "- Right-click or Space/Enter: physical knob click & drag\n"
                "- Scroll wheel: rotary knob (instantly hides cursor)"
            )

        def _to_pad(self, pos) -> tuple[int, int]:
            px = max(0, min(1023, int(pos.x() * 1024 / max(self.width(), 1))))
            py = max(0, min(1023, int(pos.y() * 1024 / max(self.height(), 1))))
            return px, py

        def mousePressEvent(self, ev):
            now = time.monotonic()
            if ev.button() == Qt.MouseButton.RightButton:
                pt = b9_pad.knob_down(now)
                if pt is not None:
                    labctl.send(encode_touch_packet(True, pt[0], pt[1]))
                    self._on_redraw()
                return
            if ev.button() == Qt.MouseButton.LeftButton:
                px, py = self._to_pad(ev.position())
                self._finger_pt = (ev.position().x(), ev.position().y())
                b9_pad.pad_down(px, py, now)
                self.update()
                self._on_redraw()

        def mouseMoveEvent(self, ev):
            if b9_pad.touching:
                now = time.monotonic()
                px, py = self._to_pad(ev.position())
                self._finger_pt = (ev.position().x(), ev.position().y())
                cx, cy = b9_pad.pad_move(px, py, now)
                if b9_pad.knob_held:
                    labctl.send(encode_touch_packet(True, cx, cy))
                self.update()
                self._on_redraw()

        def mouseReleaseEvent(self, ev):
            now = time.monotonic()
            if ev.button() == Qt.MouseButton.RightButton:
                pt = b9_pad.knob_up(now)
                if pt is not None:
                    labctl.send(encode_touch_packet(False, pt[0], pt[1]))
                    self._on_redraw()
                return
            if ev.button() == Qt.MouseButton.LeftButton and b9_pad.touching:
                self._finger_pt = None
                b9_pad.pad_up(now)
                self.update()
                self._on_redraw()

        def wheelEvent(self, ev):
            rel = b9_pad.rotary_hide()
            if rel is not None:
                labctl.send(encode_touch_packet(False, rel[0], rel[1]))
            delta = ev.angleDelta().y()
            if delta > 0:
                labctl.send(encode_knob_packet(wheel=+1))
                keypad.send(bytes([KEYPANEL["WHEEL_CW"]]))
            elif delta < 0:
                labctl.send(encode_knob_packet(wheel=-1))
                keypad.send(bytes([KEYPANEL["WHEEL_CCW"]]))
            self._on_redraw()

        def paintEvent(self, _ev):
            p = QPainter(self)
            p.setRenderHint(QPainter.RenderHint.Antialiasing)
            w, h = self.width(), self.height()
            p.fillRect(0, 0, w, h, QColor(20, 22, 26))
            # Outer rotary aluminum ring + 44mm matte capacitive surface
            p.setPen(QPen(QColor(130, 138, 150), 4))
            p.setBrush(QColor(34, 37, 43))
            p.drawEllipse(10, 10, w - 20, h - 20)
            p.setPen(QPen(QColor(72, 78, 88), 1))
            p.drawEllipse(22, 22, w - 44, h - 44)
            p.setPen(QColor(160, 168, 180))
            p.drawText(0, h - 28, w, 18, Qt.AlignmentFlag.AlignCenter, "Audi B9 44mm Pad")
            if self._finger_pt is not None:
                fx, fy = self._finger_pt
                p.setPen(QPen(QColor(255, 255, 255, 220), 2))
                p.setBrush(QColor(255, 255, 255, 90))
                p.drawEllipse(int(fx) - 10, int(fy) - 10, 20, 20)
            p.end()

    class MainScreenLabel(QLabel):
        def __init__(self):
            super().__init__("Waiting for MHI2Q Main Screen (1024x480)...")
            self.setAlignment(Qt.AlignmentFlag.AlignCenter)
            self.setMinimumSize(640, 300)
            self.setStyleSheet("background: #111; color: #aaa; border: 1px solid #333;")
            self._pressed = False

        def _map_xy(self, pos) -> tuple[int, int]:
            pm = self.pixmap()
            if pm is None or pm.isNull():
                return 0, 0
            pw, ph = pm.width(), pm.height()
            ox = (self.width() - pw) / 2.0
            oy = (self.height() - ph) / 2.0
            rx = (pos.x() - ox) * MAIN_W / max(pw, 1)
            ry = (pos.y() - oy) * MAIN_H / max(ph, 1)
            return max(0, min(MAIN_W - 1, int(rx))), max(0, min(MAIN_H - 1, int(ry)))

        def mousePressEvent(self, ev):
            if ev.button() == Qt.MouseButton.LeftButton:
                self._pressed = True
                x, y = self._map_xy(ev.position())
                labctl.send(encode_touch_packet(True, x, y))

        def mouseMoveEvent(self, ev):
            if self._pressed:
                x, y = self._map_xy(ev.position())
                labctl.send(encode_touch_packet(True, x, y))

        def mouseReleaseEvent(self, ev):
            if ev.button() == Qt.MouseButton.LeftButton and self._pressed:
                self._pressed = False
                x, y = self._map_xy(ev.position())
                labctl.send(encode_touch_packet(False, x, y))

        def wheelEvent(self, ev):
            delta = ev.angleDelta().y()
            if delta > 0:
                labctl.send(encode_knob_packet(wheel=+1))
                keypad.send(bytes([KEYPANEL["WHEEL_CW"]]))
            elif delta < 0:
                labctl.send(encode_knob_packet(wheel=-1))
                keypad.send(bytes([KEYPANEL["WHEEL_CCW"]]))

    class ViewerWindow(QMainWindow):
        def __init__(self):
            super().__init__()
            self.setWindowTitle("MHI2Q CarPlay Live Workbench — Main (1024x480) + AltScreen (1440x542)")
            self.resize(1360, 960)
            self.live_path = Path(session["live_fb"])
            self._fd = None
            self._mm: mmap.mmap | None = None
            self._last_main_seq = -1
            self._last_alt_seq = -1
            self._main_fps = 0.0
            self._alt_fps = 0.0
            self._fps_t = time.monotonic()
            self._fps_main_cnt = 0
            self._fps_alt_cnt = 0
            self._lat = 37.33182
            self._lon = -122.03118
            self._driving = False
            self._drive_thread: threading.Thread | None = None

            root = QWidget()
            self.setCentralWidget(root)
            layout = QVBoxLayout(root)
            layout.setSpacing(6)

            self.status_bar = QLabel("Connecting to live.fb...")
            self.status_bar.setStyleSheet("font-family: monospace; color: #ddd; background: #1d1f23; padding: 4px 8px;")
            layout.addWidget(self.status_bar)

            # AltScreen (Virtual Cockpit 1440x542) on top, Main Screen (1024x480) below
            self.alt_label = QLabel("Waiting for AltScreen / Virtual Cockpit (1440x542)...")
            self.alt_label.setAlignment(Qt.AlignmentFlag.AlignCenter)
            self.alt_label.setMinimumSize(720, 271)
            self.alt_label.setStyleSheet("background: #0b0d10; color: #888; border: 1px solid #333;")
            layout.addWidget(self.alt_label, stretch=5)

            self.main_label = MainScreenLabel()
            self._last_main_img: QImage | None = None
            main_row = QHBoxLayout()
            main_row.addWidget(self.main_label, stretch=1)
            self.b9_widget = B9TouchwheelWidget(self._render_main_frame)
            main_row.addWidget(self.b9_widget)
            layout.addLayout(main_row, stretch=5)

            # MMI / CarPlay Knob row
            def send_mmi(code: str):
                if code in ("WHEEL_CW", "WHEEL_CCW"):
                    rel = b9_pad.rotary_hide()
                    if rel is not None:
                        labctl.send(encode_touch_packet(False, rel[0], rel[1]))
                    self._render_main_frame()
                elif code == "WHEEL" and b9_pad.visible:
                    now = time.monotonic()
                    pt = b9_pad.knob_down(now)
                    if pt is not None:
                        labctl.send(encode_touch_packet(True, pt[0], pt[1]))
                        self._render_main_frame()
                        def _rel():
                            pt2 = b9_pad.knob_up(time.monotonic())
                            if pt2 is not None:
                                labctl.send(encode_touch_packet(False, pt2[0], pt2[1]))
                        threading.Timer(0.06, _rel).start()
                    return
                keypad.send(bytes([KEYPANEL[code]]))
                if code == "WHEEL_CW":
                    labctl.send(encode_knob_packet(wheel=+1))
                elif code == "WHEEL_CCW":
                    labctl.send(encode_knob_packet(wheel=-1))
                elif code == "WHEEL":
                    labctl.send(encode_knob_packet(buttons=1))
                    threading.Timer(0.08, lambda: labctl.send(encode_knob_packet(buttons=0))).start()
                elif code == "RETURN":
                    labctl.send(encode_knob_packet(buttons=4))
                    threading.Timer(0.08, lambda: labctl.send(encode_knob_packet(buttons=0))).start()
                elif code == "JOY_N":
                    labctl.send(encode_knob_packet(dy=-1))
                    threading.Timer(0.06, lambda: labctl.send(encode_knob_packet())).start()
                elif code == "JOY_S":
                    labctl.send(encode_knob_packet(dy=+1))
                    threading.Timer(0.06, lambda: labctl.send(encode_knob_packet())).start()
                elif code == "JOY_W":
                    labctl.send(encode_knob_packet(dx=-1))
                    threading.Timer(0.06, lambda: labctl.send(encode_knob_packet())).start()
                elif code == "JOY_E":
                    labctl.send(encode_knob_packet(dx=+1))
                    threading.Timer(0.06, lambda: labctl.send(encode_knob_packet())).start()

            self._send_mmi = send_mmi
            mmi_row = QHBoxLayout()
            mmi_row.addWidget(QLabel("MMI:"))
            for label, code in (
                ("⟲ CCW", "WHEEL_CCW"), ("● Push", "WHEEL"), ("⟳ CW", "WHEEL_CW"),
                ("Back", "RETURN"), ("Menu", "MENU"), ("HMI Sel", "PUSH_HMI"),
                ("Left Opt", "DRAWER_L"), ("Right Sel", "DRAWER_R"),
                ("▲", "JOY_N"), ("▼", "JOY_S"), ("◄", "JOY_W"), ("►", "JOY_E"),
                ("Nav", "NAVI"), ("Tel", "TEL"), ("Media", "MEDIA"), ("Radio", "RADIO"),
            ):
                btn = QPushButton(label)
                btn.clicked.connect(lambda _=False, c=code: send_mmi(c))
                mmi_row.addWidget(btn)
            layout.addLayout(mmi_row)

            # AltScreen, Audio & GPS row
            alt_row = QHBoxLayout()
            alt_row.addWidget(QLabel("AltScreen:"))
            for label, pkt in (
                ("Zoom +", encode_alt_zoom(+1)),
                ("Zoom -", encode_alt_zoom(-1)),
                ("Full", encode_alt_zone(0)),
                ("Sport", encode_alt_zone(1)),
                ("Classic", encode_alt_zone(2)),
                ("RGI On", encode_alt_rgi(True)),
                ("RGI Off", encode_alt_rgi(False)),
                ("UpMix Off", encode_upmix(0)),
                ("UpMix Norm", encode_upmix(1)),
                ("UpMix Int", encode_upmix(2)),
                ("Spatial On", encode_spatial(True)),
                ("Spatial Off", encode_spatial(False)),
            ):
                btn = QPushButton(label)
                btn.clicked.connect(lambda _=False, p=pkt: labctl.send(p))
                alt_row.addWidget(btn)
            layout.addLayout(alt_row)

            gps_row = QHBoxLayout()
            gps_row.addWidget(QLabel("GPS (vphone):"))
            for label, dlat, dlon in (("N", 0.0008, 0.0), ("S", -0.0008, 0.0),
                                      ("W", 0.0, -0.0008), ("E", 0.0, 0.0008)):
                btn = QPushButton(label)
                btn.clicked.connect(lambda _=False, la=dlat, lo=dlon: self._nudge_gps(la, lo))
                gps_row.addWidget(btn)
            self.drive_btn = QPushButton("Start Demo Drive")
            self.drive_btn.clicked.connect(self._toggle_drive)
            gps_row.addWidget(self.drive_btn)

            self.mute_btn = QPushButton("Audio: Live")
            self.mute_btn.clicked.connect(self._toggle_mute)
            gps_row.addWidget(self.mute_btn)
            gps_row.addStretch(1)
            layout.addLayout(gps_row)

            self._timer = QTimer(self)
            self._timer.timeout.connect(self._tick)
            self._timer.start(16)  # ~60 Hz polling of mmap seq counters

        def _toggle_mute(self):
            audio.muted = not audio.muted
            self.mute_btn.setText("Audio: Muted" if audio.muted else "Audio: Live")

        def _send_gps(self, lat: float, lon: float, speed: float = 12.0, course: float = 315.0):
            def worker():
                try:
                    settings = vphone_lab.profile()
                    vphone_lab.rpc(settings, "location.set", {
                        "latitude": lat, "longitude": lon, "altitude": 25.0,
                        "horizontal_accuracy": 5.0, "speed": speed, "course": course,
                    })
                except Exception:
                    pass
            threading.Thread(target=worker, daemon=True).start()

        def _nudge_gps(self, dlat: float, dlon: float):
            self._lat += dlat
            self._lon += dlon
            self._send_gps(self._lat, self._lon)

        def _toggle_drive(self):
            self._driving = not self._driving
            self.drive_btn.setText("Stop Demo Drive" if self._driving else "Start Demo Drive")
            if self._driving and (self._drive_thread is None or not self._drive_thread.is_alive()):
                def drive_loop():
                    while self._driving:
                        self._lat += 0.00025
                        self._lon -= 0.00025
                        try:
                            settings = vphone_lab.profile()
                            vphone_lab.rpc(settings, "location.set", {
                                "latitude": self._lat, "longitude": self._lon,
                                "altitude": 25.0, "horizontal_accuracy": 5.0,
                                "speed": 15.0, "course": 315.0,
                            })
                        except Exception:
                            pass
                        time.sleep(1.0)
                self._drive_thread = threading.Thread(target=drive_loop, daemon=True)
                self._drive_thread.start()

        def keyPressEvent(self, ev):
            k = ev.key()
            if k in (Qt.Key.Key_Right, Qt.Key.Key_BracketRight):
                self._send_mmi("WHEEL_CW")
            elif k in (Qt.Key.Key_Left, Qt.Key.Key_BracketLeft):
                self._send_mmi("WHEEL_CCW")
            elif k in (Qt.Key.Key_Return, Qt.Key.Key_Enter, Qt.Key.Key_Space):
                self._send_mmi("WHEEL")
            elif k in (Qt.Key.Key_Escape, Qt.Key.Key_Backspace):
                self._send_mmi("RETURN")
            elif k == Qt.Key.Key_M:
                self._send_mmi("MENU")
            elif k in (Qt.Key.Key_Plus, Qt.Key.Key_Equal):
                labctl.send(encode_alt_zoom(+1))
            elif k == Qt.Key.Key_Minus:
                labctl.send(encode_alt_zoom(-1))
            else:
                super().keyPressEvent(ev)

        def _ensure_mmap(self) -> bool:
            if self._mm is not None:
                return True
            if not self.live_path.exists() or self.live_path.stat().st_size < LIVE_SIZE:
                return False
            self._fd = os.open(str(self.live_path), os.O_RDONLY)
            self._mm = mmap.mmap(self._fd, LIVE_SIZE, access=mmap.ACCESS_READ)
            return True

        def _render_main_frame(self):
            if self._last_main_img is None:
                return
            img = self._last_main_img.copy()
            if b9_pad.visible:
                cx, cy = b9_pad.cursor_xy
                p = QPainter(img)
                p.setRenderHint(QPainter.RenderHint.Antialiasing)
                if b9_pad.mag_active and b9_pad.mag_w >= 32 and b9_pad.mag_h >= 32:
                    w = int(b9_pad.mag_w * (0.94 if b9_pad.knob_held else 1.0))
                    h = int(b9_pad.mag_h * (0.94 if b9_pad.knob_held else 1.0))
                    p.setPen(QPen(QColor(255, 255, 255, 235), 2.5))
                    p.setBrush(QColor(255, 255, 255, 72 if b9_pad.knob_held else 48))
                    p.drawRoundedRect(cx - w // 2, cy - h // 2, w, h, 14, 14)
                else:
                    palette = (
                        (36, 230, 199),  # Electric Cyan-Mint
                        (61, 128, 255),  # Electric Cobalt
                        (250, 66, 148),  # Luminous Rose
                        (255, 143, 46),  # Warm Amber-Coral
                    )
                    wk = b9_pad.wake
                    wake_env = 0.0
                    if 0.005 < wk < 0.995 and not b9_pad.knob_held:
                        wake_env = min(1.0, wk / 0.18) * max(0.0, 1.0 - max(0.0, wk - 0.28) / 0.72)
                    bl = b9_pad.bloom if not b9_pad.knob_held else 0.0
                    tb = b9_pad.turn_bloom if not b9_pad.knob_held else 0.0
                    R = 18 if b9_pad.knob_held else 20
                    if wake_env > 0.02:
                        # Variant 2 glowing plasma strands resolving into white ring
                        for k, (cr, cg, cb) in enumerate(((61, 128, 255), (255, 138, 42), (248, 64, 156))):
                            ang = b9_pad.phase * 1.3 + k * 2.094
                            ox = int(math.cos(ang) * 3.5 * wake_env)
                            oy = int(math.sin(ang) * 3.5 * wake_env)
                            p.setPen(QPen(QColor(cr, cg, cb, int(195 * wake_env)), 3.0))
                            p.setBrush(Qt.BrushStyle.NoBrush)
                            p.drawEllipse(cx + ox - R, cy + oy - R, R * 2, R * 2)
                    for amp_w, dx_w, dy_w, c_idx in ((bl, b9_pad.dir_x, b9_pad.dir_y, b9_pad.color_idx),
                                                     (tb, b9_pad.dir2_x, b9_pad.dir2_y, b9_pad.color2_idx)):
                        if amp_w > 0.02:
                            from PyQt6.QtGui import QPolygonF
                            from PyQt6.QtCore import QPointF
                            cr, cg, cb = palette[c_idx & 3]
                            base_ang = math.atan2(dy_w, dx_w)
                            amp_px = 14.5 * amp_w
                            outer_pts, inner_pts = [], []
                            for k in range(-12, 13):
                                da = k * (math.radians(72.0) / 12.0)
                                s_ang = max(0.0, 1.0 - 1.45 * (1.0 - math.cos(da)))
                                h = amp_px * (s_ang ** 3)
                                ang = base_ang + da
                                ca, sa = math.cos(ang), math.sin(ang)
                                outer_pts.append(QPointF(cx + (R + h) * ca, cy + (R + h) * sa))
                                inner_pts.append(QPointF(cx + R * ca, cy + R * sa))
                            poly = QPolygonF(outer_pts + list(reversed(inner_pts)))
                            p.setPen(Qt.PenStyle.NoPen)
                            p.setBrush(QColor(cr, cg, cb, int(175 * amp_w)))
                            p.drawPolygon(poly)
                    # Dual-tone Apple ring: tight charcoal outer keyline + crisp pure white rim + frosted press hold
                    p.setBrush(QColor(255, 255, 255, 56) if b9_pad.knob_held else Qt.BrushStyle.NoBrush)
                    p.setPen(QPen(QColor(15, 18, 22, 165), 4.6))
                    p.drawEllipse(cx - R, cy - R, R * 2, R * 2)
                    p.setBrush(Qt.BrushStyle.NoBrush)
                    p.setPen(QPen(QColor(255, 255, 255, 250), 3.2 if b9_pad.knob_held else 2.7))
                    p.drawEllipse(cx - R, cy - R, R * 2, R * 2)
                p.end()
            pm = QPixmap.fromImage(img).scaled(
                self.main_label.size(), Qt.AspectRatioMode.KeepAspectRatio,
                Qt.TransformationMode.SmoothTransformation)
            self.main_label.setPixmap(pm)

        def _tick(self):
            if not self._ensure_mmap():
                return
            hdr = parse_live_header(self._mm)
            if hdr is None:
                return

            now = time.monotonic()
            dirty_cursor = b9_pad.tick_idle(now)
            if hdr["main_seq"] != self._last_main_seq:
                self._last_main_seq = hdr["main_seq"]
                self._fps_main_cnt += 1
                raw = self._mm[LIVE_MAIN_OFF:LIVE_MAIN_OFF + MAIN_BYTES]
                self._last_main_img = QImage(raw, MAIN_W, MAIN_H, MAIN_W * 4, QImage.Format.Format_RGB32).copy()
                self._render_main_frame()
            elif dirty_cursor:
                self._render_main_frame()

            if hdr["alt_seq"] != self._last_alt_seq and hdr["alt_seq"] > 0:
                self._last_alt_seq = hdr["alt_seq"]
                self._fps_alt_cnt += 1
                raw = self._mm[LIVE_ALT_OFF:LIVE_ALT_OFF + ALT_BYTES]
                img = QImage(raw, ALT_W, ALT_H, ALT_W * 4, QImage.Format.Format_RGBA8888)
                pm = QPixmap.fromImage(img).scaled(
                    self.alt_label.size(), Qt.AspectRatioMode.KeepAspectRatio,
                    Qt.TransformationMode.SmoothTransformation)
                self.alt_label.setPixmap(pm)

            dt = now - self._fps_t
            if dt >= 1.0:
                self._main_fps = self._fps_main_cnt / dt
                self._alt_fps = self._fps_alt_cnt / dt
                self._fps_main_cnt = 0
                self._fps_alt_cnt = 0
                self._fps_t = now

            mode = "CarPlay" if hdr["scanout_active"] else "Audi HMI"
            aud = f"{audio.rate}Hz/{audio.channels}ch ({audio.packets} pkts)" if audio.packets else "idle"
            self.status_bar.setText(
                f"Main [{mode}]: seq={hdr['main_seq']} ({self._main_fps:.1f} fps)  |  "
                f"AltScreen [{hdr['alt_coded_w']}x{hdr['alt_coded_h']}]: seq={hdr['alt_seq']} ({self._alt_fps:.1f} fps)  |  "
                f"Audio: {aud}  |  Dir: {session['directory']}"
            )

        def closeEvent(self, ev):
            self._driving = False
            self._timer.stop()
            audio.stop()
            keypad.close()
            labctl.close()
            if self._mm is not None:
                self._mm.close()
                self._mm = None
            if self._fd is not None:
                os.close(self._fd)
                self._fd = None
            if child_proc is not None and child_proc.poll() is None:
                child_proc.send_signal(signal.SIGTERM)
                try:
                    child_proc.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    child_proc.kill()
            ev.accept()

    app = QApplication(sys.argv)
    win = ViewerWindow()
    win.show()
    return app.exec()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--session", type=Path, help="attach to an existing live-session.json")
    parser.add_argument("--installer", type=Path, help="launch a new interactive wired mc --live session with this installer ZIP")
    parser.add_argument("--image", type=Path, default=LAB / "wired-stocksi.ifs")
    parser.add_argument("--no-phone", action="store_true", help="boot mc without vphone when launching")
    args = parser.parse_args()

    child = None
    if args.installer is not None:
        cmd = [sys.executable, "-m", "tests.carplay_lab.mhi2q.wired", "mc",
               "--menu", "--live", "--installer", str(args.installer.resolve()),
               "--image", str(args.image.resolve())]
        if args.no_phone:
            cmd.append("--no-phone")
        child = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        session_path = None
        assert child.stdout is not None
        for line in child.stdout:
            sys.stdout.write(line)
            sys.stdout.flush()
            if line.startswith("LIVE_SESSION "):
                session_path = Path(line.split(" ", 1)[1].strip())
                break
        if session_path is None:
            raise SystemExit("wired --live exited before creating a session")
        # Drain stdout in background so the child never blocks on pipe writes.
        threading.Thread(target=lambda: [sys.stdout.write(l) for l in child.stdout], daemon=True).start()
        session = json.loads(session_path.read_text())
    else:
        path = (args.session or (LAB / "live-session.json")).resolve(strict=True)
        session = json.loads(path.read_text())
    raise SystemExit(run_gui(session, child))


if __name__ == "__main__":
    main()
