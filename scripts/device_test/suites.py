"""On-device test suites. Each suite is a function taking the Runner.

Steps start from a known screen via CMD:GOTO, so they don't depend on how many
recent books sit on Home or how the user arranged Apps. Button names are
physical buttons (front: BACK CONFIRM LEFT RIGHT; side: UP DOWN; POWER), so a
user's front-button remap changes what they do -- run on default mapping.
"""

from __future__ import annotations

import re
import time

# Screens CMD:GOTO can open, and the activity name each one lands on.
GOTO_SCREENS = {
    "Home": "Home",
    "Apps": "Apps",
    "FileBrowser": "FileBrowser",
    "Settings": "Settings",
    "Library": "Library",
    "RecentBooks": "RecentBooks",
    "Dictionary": "Dictionary",
    "Plugins": "PluginCatalog",
}

LEAK_CYCLES = 5
LEAK_TOLERANCE = 4096
MIN_MAX_ALLOC_SOAK = 12_000
HOME_SETTLE_S = 3.0  # Home render + cover snapshot  # bytes of drift allowed at Home after repeated round trips


GOTO_SETTLE_S = 1.5  # Home draws covers first, then text; let the screen finish


def goto(screen: str):
    def run(dev):
        dev.command(f"GOTO {screen}")
        dev.drain(GOTO_SETTLE_S)

    return run


def press(button: str, ms: int = 80, settle: float = 0.6):
    return lambda dev: dev.press(button, ms, settle)


def seq(*fns):
    def run(dev):
        for fn in fns:
            fn(dev)

    return run


# --- suites ---------------------------------------------------------------


def smoke(r) -> None:
    """Every main screen opens, draws, and returns Home without a crash or leak."""
    r.step("Home", goto("Home"), expect="Home")
    r.step("Home: next item", press("DOWN"), expect="Home")
    r.step("Home: previous item", press("UP"), expect="Home")
    for screen, activity in GOTO_SCREENS.items():
        if screen == "Home":
            continue
        r.step(f"Open {screen}", goto(screen), expect=activity)
        r.step(f"{screen}: next item", press("DOWN"), expect=activity)
        r.step(f"{screen}: Back", press("BACK"), shot=False)
        r.step("Back on Home", goto("Home"), expect="Home", shot=False)
    leak_check(r)


def file_browser(r) -> None:
    """The 2.0.0 file browser port: transfer row, entry actions, confirm lock."""
    r.step("Open file browser at root", goto("FileBrowser"), expect="FileBrowser")
    # Row 0 at the SD root is the synthetic File Transfer row (Confirm on it
    # restarts into File Transfer, so it isn't activated here).
    r.step("Move to first file/folder", press("DOWN"), expect="FileBrowser")
    r.step("Hold Confirm: file actions menu", press("CONFIRM", 1300), expect="FileBrowser")
    r.step("Back closes the menu", press("BACK"), expect="FileBrowser")
    r.step("Scroll down 3", seq(press("DOWN"), press("DOWN"), press("DOWN")), expect="FileBrowser")
    r.step("Scroll up 3", seq(press("UP"), press("UP"), press("UP")), expect="FileBrowser")
    r.step("Back at root goes Home", press("BACK"), expect="Home")

    # A Confirm still held when the browser opens must not activate a row.
    def open_with_confirm_held(dev):
        dev.command("PRESS CONFIRM 900")  # returns at once; the press runs on-device
        dev.drain(0.25)  # past the input debounce, so the browser sees Confirm held
        dev.command("GOTO FileBrowser")
        dev.drain(1.5)

    r.step("Open with Confirm held: nothing activates", open_with_confirm_held, expect="FileBrowser")
    r.step("Back to Home", goto("Home"), expect="Home", shot=False)

    if not r.allow_destructive:
        r.step("Rename/delete skipped (needs --allow-destructive)", lambda d: None, shot=False)


def leak_check(r) -> None:
    """Repeated screen round trips must not leave memory behind at Home."""
    # Home allocates its ~43 KB cover snapshot only after the first render, so
    # read the baseline once that has settled, never straight after GOTO.
    def settle_home(dev):
        dev.command("GOTO Home")
        dev.drain(HOME_SETTLE_S)

    r.step("Leak check: baseline at Home", settle_home, expect="Home", shot=False)
    base = r.dev.state().free_heap

    def cycles(dev):
        for _ in range(LEAK_CYCLES):
            for screen in ("FileBrowser", "Apps", "Settings"):
                dev.command(f"GOTO {screen}")
                dev.drain(1.2)
            settle_home(dev)
        time.sleep(0.5)
        after = dev.state().free_heap
        drift = base - after
        if drift > LEAK_TOLERANCE:
            raise AssertionError(f"Home heap dropped {drift} bytes after {LEAK_CYCLES} round trips ({base} -> {after})")

    r.step(f"Leak check: {LEAK_CYCLES} round trips", cycles, expect="Home")


# --- detailed: read-only walk through every screen, the reader and a soak ---

SOAK_CYCLES = 15
SOAK_TOLERANCE = 4096
PAGE_TURNS = 5
PAGE_PRESS_MS = 150
PAGE_TURN_SETTLE_S = 3.0
CHAPTER_BUILD_S = 5.0
READER_OPEN_SETTLE_S = 8.0
LIBRARY_TABS = 3       # Recent, Title, Author
SETTINGS_CARDS = 6     # category cards on touch boards
# Pixels allowed to differ between "before" and "after" frames of the same
# page: the status bar clock and battery can tick between the two.
SAME_PAGE_MAX_DIFF = 0.01

# Opened directly, then Back only: Up/Down in Tasbih adds to the real count,
# Confirm in Gym starts a catalog sync, Confirm in Stopwatch starts timing.
STANDALONE_APPS = {
    "Games": "GamesMenu",
    "Tasbih": "Tasbih",
    "Stopwatch": "Stopwatch",
    "Pomodoro": "Stopwatch",
    "Gym": "Gym",
    "Stats": "Stats",
}

READER_ACTIVITIES = ("EpubReader", "Reader")


def _frame_diff(a, b) -> float:
    pa, wa, ha = a
    pb, wb, hb = b
    if (wa, ha) != (wb, hb) or len(pa) != len(pb):
        return 1.0
    differing = sum(bin(x ^ y).count("1") for x, y in zip(pa, pb))
    return differing / (wa * ha)


def _wait_reader(dev, timeout: float = 25.0):
    end = time.time() + timeout
    st = dev.state()
    while not st.activity.endswith("Reader") and time.time() < end:
        dev.drain(0.5)
        st = dev.state()
    if not st.activity.endswith("Reader"):
        raise AssertionError(f"reader did not open, on {st.activity}")
    dev.drain(READER_OPEN_SETTLE_S)  # chapter layout + first page incl. anti-aliasing
    return st


def reader(r) -> None:
    """Open the Quran, page forward and back, open and close the reader menu."""
    # Reader: the book on Home's main tile. Paging N forward and N back must land
    # on the same page, so reading progress ends where it started.
    frames = {}

    def open_quran(dev):
        dev.command("GOTO Quran")
        _wait_reader(dev)

    r.step("Reader: open Quran", open_quran)
    if r.results[-1]["ok"]:
        frames["start"] = r.dev.last_frame
        # A press while the page is still drawing (anti-aliased passes, or a new
        # chapter's layout build) is never seen, so pace turns to the slowest board.
        turn = PAGE_TURN_SETTLE_S
        first_turn = press("DOWN", PAGE_PRESS_MS, turn + CHAPTER_BUILD_S)
        r.step(
            f"Reader: {PAGE_TURNS} pages forward",
            seq(first_turn, *[press("DOWN", PAGE_PRESS_MS, turn) for _ in range(PAGE_TURNS - 1)]),
        )
        moved = r.dev.last_frame
        r.step(f"Reader: {PAGE_TURNS} pages back", seq(*[press("UP", PAGE_PRESS_MS, turn) for _ in range(PAGE_TURNS)]))
        end = r.dev.last_frame

        def check_pages(dev):
            if frames["start"] is None or moved is None or end is None:
                raise AssertionError("missing reader frames")
            fwd = _frame_diff(frames["start"], moved)
            back = _frame_diff(frames["start"], end)
            if fwd <= SAME_PAGE_MAX_DIFF:
                raise AssertionError(f"page did not change going forward (diff {fwd:.3%})")
            if back > SAME_PAGE_MAX_DIFF:
                raise AssertionError(f"not back on the starting page (diff {back:.3%}); reading position moved")

        r.step("Reader: returned to the starting page", check_pages, shot=False)
        r.step("Reader: menu", press("CONFIRM"))
        if not r.dev.state().touch:
            # Touch boards open a bottom panel whose Down jumps to the next chapter.
            r.step("Reader menu: next item", press("DOWN"))
        r.step("Reader menu: close", press("BACK"))
        r.step("Reader: exit to Home", press("BACK", 80, 1.5), expect="Home")


def detailed(r) -> None:
    """Read-only pass over every screen, tab, app and the reader, then a soak."""
    smoke(r)

    if r.dev.state().touch:
        # Touch boards open Settings on a category grid: open each card and Back
        # out of it. Confirm is never pressed inside a category.
        r.step("Settings: category grid", goto("Settings"), expect="Settings")
        for i in range(SETTINGS_CARDS):
            r.step(f"Settings: category {i + 1}", press("CONFIRM"), expect="Settings")
            r.step(f"Settings: category {i + 1} Back", press("BACK"), expect="Settings", shot=False)
            r.step(f"Settings: next card ({i + 1})", press("DOWN"), expect="Settings", shot=False)
        r.step("Settings: Back to Home", press("BACK"), expect="Home", shot=False)
    else:
        # Confirm on the tab bar only steps tabs; a full lap ends where it began.
        r.step("Settings: open on tab bar", goto("Settings"), expect="Settings")
        for i in range(1, 8):
            r.step(f"Settings: next tab ({i})", press("CONFIRM"), expect="Settings")
        r.step("Settings: Back to Home", press("BACK"), expect="Home", shot=False)

    r.step("Library: open on tab bar", goto("Library"), expect="Library")
    for i in range(1, LIBRARY_TABS + 1):
        r.step(f"Library: tab {i % LIBRARY_TABS + 1}", press("CONFIRM"), expect="Library")
    r.step("Library: scroll into list", seq(press("DOWN"), press("DOWN")), expect="Library")
    r.step("Library: home", goto("Home"), expect="Home", shot=False)

    r.step("Recent books: scroll", seq(goto("RecentBooks"), press("DOWN"), press("DOWN")), expect="RecentBooks")
    r.step("Recent books: home", goto("Home"), expect="Home", shot=False)

    for target, activity in STANDALONE_APPS.items():
        r.step(f"App {target}", goto(target), expect=activity)
        if target == "Games":
            r.step("Games: next item", press("DOWN"), expect=activity)
        r.step(f"App {target}: Back", press("BACK"), expect="Home", shot=False)

    reader(r)

    def soak(dev):
        dev.command("GOTO Home")
        dev.drain(HOME_SETTLE_S)
        base = dev.state()
        floor = base.max_alloc
        for _ in range(SOAK_CYCLES):
            for screen in ("FileBrowser", "Apps", "Settings", "Library", "RecentBooks", "Stats", "Dictionary"):
                dev.command(f"GOTO {screen}")
                dev.drain(1.0)
                floor = min(floor, dev.state().max_alloc)
            dev.command("GOTO Home")
            dev.drain(HOME_SETTLE_S)
        after = dev.state()
        floor = min(floor, after.max_alloc)
        drift = base.free_heap - after.free_heap
        r.results_note = (
            f"heap {base.free_heap} -> {after.free_heap}, largest block {base.max_alloc} -> {after.max_alloc}, "
            f"lowest largest block {floor}, lowest ever free {after.min_free_heap}"
        )
        print(f"       soak: {r.results_note}")
        if drift > SOAK_TOLERANCE:
            raise AssertionError(f"Home heap dropped {drift} bytes over {SOAK_CYCLES} cycles")
        if floor < MIN_MAX_ALLOC_SOAK:
            raise AssertionError(f"largest free block fell to {floor} during the soak")

    r.step(f"Soak: {SOAK_CYCLES} laps of 8 screens", soak, expect="Home")


# --- performance: press-to-screen-updated time for everyday actions ---

PERF_REPEATS = 3


def _timed(cmd_seq, label):
    """Runs the setup commands, then times the last one PERF_REPEATS times."""

    def run(dev):
        samples = []
        for _ in range(PERF_REPEATS):
            for cmd in cmd_seq[:-1]:
                dev.command(cmd)
                dev.drain(READER_OPEN_SETTLE_S if cmd == "GOTO Quran" else GOTO_SETTLE_S + 1.5)
            ms, steps = dev.measure(cmd_seq[-1])
            if ms is not None:
                samples.append(ms)
            dev.drain(0.5)
        if not samples:
            raise AssertionError(f"{label}: screen never refreshed")
        samples.sort()
        med = samples[len(samples) // 2]
        dev.perf.append((label, med, samples))
        return f"median {med:.0f} ms (runs: {', '.join(f'{x:.0f}' for x in samples)})"

    return run


PERF_CASES = [
    ("Open Home", ["GOTO Apps", "GOTO Home"]),
    ("Home: move selection", ["GOTO Home", "PRESS DOWN 80"]),
    ("Open Apps", ["GOTO Home", "GOTO Apps"]),
    ("Open file browser", ["GOTO Home", "GOTO FileBrowser"]),
    ("File browser: scroll", ["GOTO FileBrowser", "PRESS DOWN 80"]),
    ("Open Settings", ["GOTO Home", "GOTO Settings"]),
    ("Open Library", ["GOTO Home", "GOTO Library"]),
    ("Open Recent books", ["GOTO Home", "GOTO RecentBooks"]),
    ("Open Stats", ["GOTO Home", "GOTO Stats"]),
    ("Open Dictionary", ["GOTO Home", "GOTO Dictionary"]),
    ("Open the Quran (reader)", ["GOTO Home", "GOTO Quran"]),
    ("Reader: next page", ["PRESS DOWN 150"]),
    ("Reader: previous page", ["PRESS UP 150"]),
    ("Back to Home from the reader", ["GOTO Quran", "PRESS BACK 80"]),
]


def performance(r) -> None:
    """Times everyday actions from press to finished screen update (median of 3)."""
    r.dev.perf = []
    for label, cmds in PERF_CASES:
        if label.startswith("Reader:"):
            # Page turns need the book open; balance forward/back so position is kept.
            r.dev.command("GOTO Quran")
            r.dev.drain(READER_OPEN_SETTLE_S)
        r.step(f"Perf: {label}", _timed(cmds, label), shot=False)
        if label == "Reader: next page":
            for _ in range(PERF_REPEATS):
                r.dev.press("UP", PAGE_PRESS_MS, PAGE_TURN_SETTLE_S)
        if label == "Reader: previous page":
            for _ in range(PERF_REPEATS):
                r.dev.press("DOWN", PAGE_PRESS_MS, PAGE_TURN_SETTLE_S)
    r.step("Perf: back Home", goto("Home"), expect="Home")


# --- Midad account library (Home's Library tile) ---

EBOOKS_LOG = re.compile(r"\[(OPDS|VTLS|HTTP|HTTPDL|WIFI|WiFi|NET|COVER|OPDSC|TLS|FOULAD)\]|MEMORY_E|-125|401|403|404|timeout|Timeout")


def _ebooks_lines(dev, start: int) -> list[str]:
    return [l for l in dev.log_lines[start:] if EBOOKS_LOG.search(l) and "Wait complete" not in l]


EBOOKS_TOP_ENTRIES = 2  # All Readers' Libraries, Midad Store


def ebooks(r) -> None:
    """Open the Midad account library, browse it read-only, and time it."""
    dev = r.dev
    dev.perf = getattr(dev, "perf", [])
    def home_first(dev):
        if dev.state().activity == "OpdsBookBrowser":
            dev.expect_restart(30.0)  # leaving the catalog restarts to drop WiFi
        dev.command("GOTO Home")
        end = time.time() + 40
        while time.time() < end:
            dev.drain(1.0)
            try:
                if dev.state().activity == "Home":
                    break
            except Exception:  # noqa: BLE001 - port re-enumerating after a restart
                continue
        dev.drain(HOME_SETTLE_S)

    r.step("Home before the library", home_first, expect="Home")

    def open_library(dev):
        start = len(dev.log_lines)
        ms, steps = dev.measure("GOTO Ebooks", quiet=6.0, timeout=120.0)
        if dev.state().activity == "Home":
            # Older image without GOTO Ebooks: Home's Library tile sits right after
            # the cover row, one Down from the first cover on a single-book shelf.
            start = len(dev.log_lines)
            dev.press("DOWN", 80, 1.5)
            ms, steps = dev.measure("PRESS CONFIRM 80", quiet=6.0, timeout=120.0)
        st = dev.state()
        lines = _ebooks_lines(dev, start)
        r.ebooks_log = getattr(r, "ebooks_log", []) + ["--- open ---"] + lines
        dev.perf.append(("Open Midad library (until screen settles)", ms or 0.0, [ms or 0.0]))
        note = f"{ms:.0f} ms to settle, on {st.activity}" if ms else f"no refresh, on {st.activity}"
        feed = [l for l in lines if "feed loaded" in l]
        if feed:
            note += "; " + feed[-1].split("] ", 2)[-1]
        errs = [l for l in lines if "[ERR]" in l]
        if errs:
            note += f"; {len(errs)} error line(s), first: " + errs[0].split("] ", 2)[-1][:160]
        if st.activity != "OpdsBookBrowser":
            raise AssertionError(note)
        return note

    r.step("Open Midad library", open_library)

    def scroll(dev):
        start = len(dev.log_lines)
        ms, _ = dev.measure("PRESS DOWN 80", quiet=3.0, timeout=60.0)
        r.ebooks_log += ["--- scroll ---"] + _ebooks_lines(dev, start)
        return f"{ms:.0f} ms" if ms else "no refresh"

    def open_entry(index):
        def run(dev):
            start = len(dev.log_lines)
            for _ in range(index):
                dev.press("DOWN", 80, 1.2)
            ms, _ = dev.measure("PRESS CONFIRM 80", quiet=5.0, timeout=120.0)
            lines = _ebooks_lines(dev, start)
            r.ebooks_log += [f"--- open entry {index + 1} ---"] + lines
            fetch = [l for l in lines if "FETCH" in l or "feed loaded" in l]
            errs = [l for l in lines if "[ERR]" in l]
            note = f"{ms:.0f} ms" if ms else "no refresh"
            if fetch:
                note += "; " + fetch[-1].split("] ", 2)[-1][:200]
            if errs:
                note += f"; {len(errs)} error line(s): " + errs[0].split("] ", 2)[-1][:200]
            return note

        return run

    def back_to_top(dev):
        start = len(dev.log_lines)
        ms, _ = dev.measure("PRESS BACK 80", quiet=4.0, timeout=60.0)
        r.ebooks_log += ["--- back ---"] + _ebooks_lines(dev, start)
        return f"{ms:.0f} ms" if ms else "no refresh"

    for index in range(EBOOKS_TOP_ENTRIES):
        r.step(f"Library: open folder {index + 1}", open_entry(index), expect="OpdsBookBrowser")
        r.step(f"Library: folder {index + 1} scroll", scroll, expect="OpdsBookBrowser")
        r.step(f"Library: back from folder {index + 1}", back_to_top, expect="OpdsBookBrowser")

    def leave(dev):
        dev.expect_restart(30.0)  # leaving the catalog drops WiFi with a silent restart
        dev.press("BACK", 80, 1.0)
        end = time.time() + 40
        st = None
        while time.time() < end:
            dev.drain(1.0)
            try:
                st = dev.state()
            except Exception:  # noqa: BLE001 - port re-enumerating after the restart
                continue
            if st.activity == "Home":
                break
        dev.drain(HOME_SETTLE_S)
        return f"back on {st.activity if st else '?'}"

    r.step("Leave the library", leave, expect="Home")

    def home_after(dev):
        ms, _ = dev.measure("PRESS DOWN 80")
        dev.perf.append(("Home: move selection after the library", ms or 0.0, [ms or 0.0]))
        return f"{ms:.0f} ms" if ms else "no refresh"

    r.step("Home speed after the library", home_after, expect="Home")


SUITES = {
    "smoke": smoke,
    "file_browser": file_browser,
    "leak": leak_check,
    "detailed": detailed,
    "reader": reader,
    "performance": performance,
    "ebooks": ebooks,
}
