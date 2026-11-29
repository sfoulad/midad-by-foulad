"""USB-serial driver for on-device Midad tests.

Talks to the firmware's `CMD:` serial interface (src/main.cpp):
  CMD:SCREENSHOT          raw 1bpp framebuffer (native panel orientation)
  CMD:STATE               activity name, heap, panel size   (MIDAD_TEST_HOOKS builds)
  CMD:PRESS <btn> <ms>    hold a physical button for <ms>   (MIDAD_TEST_HOOKS builds)

Injected presses enter the SDK InputManager as raw button state, so they go
through the same debounce, hold-time and long-press logic as a real finger.

Every serial line is scanned for crash signatures and unexpected reboots, so a
test step that panics the device fails even if the screen looks right.
"""

from __future__ import annotations

import glob
import platform
import re
import struct
import time
import zlib
from dataclasses import dataclass, field
from pathlib import Path

import serial  # pyserial (bundled with PlatformIO's penv)

BUTTONS = ("BACK", "CONFIRM", "LEFT", "RIGHT", "UP", "DOWN", "POWER")

CRASH_PATTERNS = re.compile(
    r"Guru Meditation|abort\(\) was called|Backtrace:|panic|LoadProhibited|StoreProhibited|"
    r"InstrFetchProhibited|IllegalInstruction|Stack canary|stack overflow|assert failed|"
    r"CORRUPT HEAP|Task watchdog got triggered",
    re.IGNORECASE,
)
REBOOT_PATTERNS = re.compile(r"^(ESP-ROM:|rst:0x|Starting CrossPoint|\[BOOT\])")
# Restarts the firmware announces on purpose: Home reboots once to build a new
# book's cover thumbnail with a fresh heap.
ANNOUNCED_RESTART = re.compile(r"HOME scan: .*-> reboot")
ANNOUNCED_RESTART_WINDOW_S = 15.0


@dataclass
class DeviceState:
    activity: str
    free_heap: int
    max_alloc: int
    min_free_heap: int
    width: int
    height: int
    screen_width: int
    screen_height: int
    uptime_ms: int
    raw: str = ""
    touch: bool = False


@dataclass
class Incident:
    kind: str  # "crash" | "reboot" | "expected-restart" (announced, not a failure)
    line: str
    at: float = field(default_factory=time.time)


def auto_port() -> str:
    pattern = "/dev/tty.usbmodem*" if platform.system() == "Darwin" else "/dev/ttyACM*"
    ports = sorted(glob.glob(pattern))
    if not ports:
        raise RuntimeError("No device port found; is the reader plugged in and awake?")
    return ports[0]


def write_png(path: Path, pixels: bytes, width: int, height: int) -> None:
    """Writes a 1-bit grayscale PNG. `pixels` is row-major 1bpp, MSB first, 1 = white."""
    stride = (width + 7) // 8
    raw = b"".join(b"\x00" + pixels[y * stride : (y + 1) * stride] for y in range(height))

    def chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 1, 0, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(raw, 9))
    png += chunk(b"IEND", b"")
    path.write_bytes(png)


def rotate_1bpp_cw(pixels: bytes, width: int, height: int) -> tuple[bytes, int, int]:
    """Rotates a 1bpp image 90 degrees clockwise. Returns (pixels, new_width, new_height)."""
    stride = (width + 7) // 8
    new_w, new_h = height, width
    new_stride = (new_w + 7) // 8
    out = bytearray(b"\xff" * (new_stride * new_h))
    for y in range(height):
        row = pixels[y * stride : (y + 1) * stride]
        for x in range(width):
            if not (row[x >> 3] >> (7 - (x & 7))) & 1:  # black pixel
                nx, ny = height - 1 - y, x
                out[ny * new_stride + (nx >> 3)] &= ~(1 << (7 - (nx & 7))) & 0xFF
    return bytes(out), new_w, new_h


class MidadDevice:
    def __init__(self, port: str | None = None, baud: int = 115200, log_path: Path | None = None):
        self.port = port or auto_port()
        self.baud = baud
        self.log_path = log_path
        self.incidents: list[Incident] = []
        self.log_lines: list[str] = []
        self._log_file = open(log_path, "a", encoding="utf-8") if log_path else None
        self.ser: serial.Serial | None = None
        self.connect()

    # --- connection -------------------------------------------------------
    def connect(self, timeout: float = 20.0) -> None:
        deadline = time.time() + timeout
        last_err: Exception | None = None
        while time.time() < deadline:
            try:
                self.ser = serial.Serial(self.port, self.baud, timeout=0.2)
                return
            except (serial.SerialException, OSError) as err:
                last_err = err
                # USB-CDC re-enumerates after a reset; the port name can change.
                try:
                    self.port = auto_port()
                except RuntimeError:
                    pass
                time.sleep(0.5)
        raise RuntimeError(f"Could not open {self.port}: {last_err}")

    def close(self) -> None:
        if self.ser:
            self.ser.close()
        if self._log_file:
            self._log_file.close()

    # --- line handling ----------------------------------------------------
    def _record(self, line: str) -> None:
        self.log_lines.append(line)
        if self._log_file:
            self._log_file.write(line + "\n")
            self._log_file.flush()
        if ANNOUNCED_RESTART.search(line):
            self._restart_expected_until = time.time() + ANNOUNCED_RESTART_WINDOW_S
        if CRASH_PATTERNS.search(line):
            self.incidents.append(Incident("crash", line))
        elif REBOOT_PATTERNS.search(line):
            expected = time.time() < getattr(self, "_restart_expected_until", 0.0)
            self.incidents.append(Incident("expected-restart" if expected else "reboot", line))

    def _readline(self) -> str | None:
        try:
            raw = self.ser.readline()
        except (serial.SerialException, OSError):
            self.incidents.append(Incident("reboot", "serial port dropped"))
            self.connect()
            return None
        if not raw:
            return None
        line = raw.decode("utf-8", errors="replace").rstrip("\r\n")
        self._record(line)
        return line

    def drain(self, seconds: float = 0.3) -> list[str]:
        """Reads (and crash-scans) whatever the device logs for `seconds`."""
        end = time.time() + seconds
        lines = []
        while time.time() < end:
            line = self._readline()
            if line is not None:
                lines.append(line)
        return lines

    def expect_restart(self, seconds: float = 20.0) -> None:
        """The next restart within `seconds` is a designed one (silent restart)."""
        self._restart_expected_until = time.time() + seconds

    def measure(self, cmd: str, quiet: float = 1.5, timeout: float = 45.0) -> tuple[float | None, int]:
        """Sends CMD:<cmd> and times it until the screen finishes updating.

        Returns (ms from send to the last display-refresh step, refresh steps seen),
        or (None, 0) if nothing refreshed. Done = no refresh step for `quiet` s.
        """
        t0 = time.time()
        lines = self.command(cmd)
        last = None
        steps = 0
        for line in lines:
            if "Wait complete" in line:
                last, steps = time.time(), steps + 1
        end = t0 + timeout
        while time.time() < end:
            if last is not None and time.time() - last >= quiet:
                break
            line = self._readline()
            if line is not None and "Wait complete" in line:
                last, steps = time.time(), steps + 1
        if last is None:
            return None, 0
        return (last - t0) * 1000.0, steps

    def command(self, cmd: str, timeout: float = 5.0) -> list[str]:
        """Sends CMD:<cmd> and returns the lines logged up to its CMDACK."""
        self.ser.reset_input_buffer()
        self.ser.write(f"CMD:{cmd}\n".encode())
        name = cmd.split()[0]
        end = time.time() + timeout
        lines = []
        while time.time() < end:
            line = self._readline()
            if line is None:
                continue
            lines.append(line)
            if line.startswith(f"CMDACK:{name}"):
                return lines
            if line.startswith("CMDERR:"):
                raise RuntimeError(f"{cmd}: {line} (is this a MIDAD_TEST_HOOKS build?)")
        raise TimeoutError(f"No CMDACK for {cmd}")

    # --- primitives -------------------------------------------------------
    def state(self) -> DeviceState:
        for line in self.command("STATE"):
            if line.startswith("STATE:"):
                kv = dict(re.findall(r"(\w+)=(\S+)", line))
                return DeviceState(
                    activity=kv.get("activity", "?"),
                    free_heap=int(kv.get("heap", 0)),
                    max_alloc=int(kv.get("maxAlloc", 0)),
                    min_free_heap=int(kv.get("minHeap", 0)),
                    width=int(kv.get("w", 0)),
                    height=int(kv.get("h", 0)),
                    screen_width=int(kv.get("sw", 0)),
                    screen_height=int(kv.get("sh", 0)),
                    uptime_ms=int(kv.get("uptime", 0)),
                    raw=line,
                    touch=kv.get("touch") == "1",
                )
        raise RuntimeError("STATE reply missing")

    def press(self, button: str, ms: int = 80, settle: float = 0.6) -> None:
        button = button.upper()
        if button not in BUTTONS:
            raise ValueError(f"unknown button {button}; one of {BUTTONS}")
        self.command(f"PRESS {button} {ms}")
        # The press runs on the device for `ms`; let it finish and the screen redraw.
        self.drain(ms / 1000.0 + settle)

    def hold(self, button: str, ms: int = 1500, settle: float = 0.8) -> None:
        self.press(button, ms, settle)

    def wait_for_activity(self, name: str, timeout: float = 10.0) -> DeviceState:
        end = time.time() + timeout
        st = self.state()
        while st.activity != name and time.time() < end:
            self.drain(0.4)
            st = self.state()
        if st.activity != name:
            raise AssertionError(f"expected screen {name}, still on {st.activity}")
        return st

    def screenshot(self, path: Path) -> Path:
        """Saves the current framebuffer as a PNG, rotated to the UI orientation."""
        st = self.state()
        self.ser.reset_input_buffer()
        self.ser.write(b"CMD:SCREENSHOT\n")
        end = time.time() + 10
        size = None
        while time.time() < end and size is None:
            line = self._readline()
            if line and line.startswith("SCREENSHOT_START:"):
                size = int(line.split(":", 1)[1])
        if size is None:
            raise TimeoutError("no SCREENSHOT_START")
        data = b""
        while len(data) < size and time.time() < end + 10:
            data += self.ser.read(size - len(data))
        if len(data) != size:
            raise RuntimeError(f"screenshot truncated: {len(data)}/{size}")
        self.drain(0.2)  # consume SCREENSHOT_END + CMDACK

        w, h = st.width, st.height
        if w * h // 8 != size:  # older firmware without STATE dims: assume 800x480
            w, h = 800, 480
        pixels = data
        # Native framebuffer is landscape; portrait UI means it was drawn rotated.
        if st.screen_width and st.screen_width != w:
            pixels, w, h = rotate_1bpp_cw(pixels, w, h)
        self.last_frame = (pixels, w, h)
        path.parent.mkdir(parents=True, exist_ok=True)
        write_png(path, pixels, w, h)
        return path
