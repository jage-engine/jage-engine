"""Whether a test may open a window (manual 01, "Test windows"): only a run that sets JAGE_GUI_TESTS=1, which the GUI job alone does."""
from __future__ import annotations

import os

GUI_VARIABLE = "JAGE_GUI_TESTS"


def windows_allowed() -> bool:
    return os.environ.get(GUI_VARIABLE) == "1"


def window_mode() -> list[str]:
    """The player's arguments for a run that may draw in a window: none where the run declares it may, else --offscreen; one line says which."""
    if windows_allowed():
        print(f"windows: {GUI_VARIABLE}=1 declares that this run may open windows: the player opens its game window", flush=True)
        return []
    print(f"windows: offscreen, no window opens: {GUI_VARIABLE} is not 1 (only the GUI job sets it)", flush=True)
    return ["--offscreen"]
