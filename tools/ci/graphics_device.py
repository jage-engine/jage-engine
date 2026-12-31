"""The declared graphics device of a test machine, the rule of jage::test::graphics_device_declared() (manual 01, "Test presets")."""
import os
import sys


def device_declared():
    """macOS and Windows, or JAGE_REQUIRE_VULKAN set and not 0; never with JAGE_RHI_NO_NATIVE_DEVICE=1."""
    if os.environ.get("JAGE_RHI_NO_NATIVE_DEVICE") == "1":
        return False
    return sys.platform in ("darwin", "win32") or os.environ.get("JAGE_REQUIRE_VULKAN", "") not in ("", "0")


def no_device(output):
    """The player or the build said it found no graphics device."""
    return "no native graphics device" in output or "needs a graphics device" in output


def skip_without_device(what, output):
    """A device the run needed was not made: fails where one is declared, else says what is not checked and exits 77 (ctest: Skipped)."""
    assert not device_declared(), f"a graphics device is declared on this machine and none was made: {output[-2000:]}"
    print(f"no graphics device: {what} is not checked")
    sys.exit(77)
