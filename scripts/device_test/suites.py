"""On-device test suites. Each suite is a function taking the Runner.

Steps start from a known screen via CMD:GOTO, so they don't depend on how many
recent books sit on Home or how the user arranged Apps. Button names are
physical buttons (front: BACK CONFIRM LEFT RIGHT; side: UP DOWN; POWER), so a
user's front-button remap changes what they do -- run on default mapping.
"""

from __future__ import annotations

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
HOME_SETTLE_S = 3.0  # Home render + cover snapshot  # bytes of drift allowed at Home after repeated round trips


GOTO_SETTLE_S = 1.5  # Home draws covers first, then text; let the screen finish


def goto(screen: str):
    def run(dev):
        dev.command(f"GOTO {screen}")
        dev.drain(GOTO_SETTLE_S)

    return run


def press(button: str, ms: int = 80):
    return lambda dev: dev.press(button, ms)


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


SUITES = {
    "smoke": smoke,
    "file_browser": file_browser,
    "leak": leak_check,
}
