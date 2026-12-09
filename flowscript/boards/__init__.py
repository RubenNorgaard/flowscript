"""Host profiles of the boards the FlowScript device runtime supports (esp/ in the repository).

    flowscript.boards.profile("esp32c6-devkitc-1")    # a HostProfile
    flowscript.boards.BOARDS                          # board -> profile file
"""
import os

from ..hostprofile import HostProfile

__all__ = ["BOARDS", "profile", "path"]

# every supported board offers the same externs and events (pins differ: see esp/README.md;
# a XIAO's LED is single-colour: led(r, g, b) turns it on if any colour is above 0)
BOARDS = {
    "esp32c6-devkitc-1": "esp32_devkit.fsh",
    "esp32c3-devkitm-1": "esp32_devkit.fsh",
    "esp32s3-devkitc-1": "esp32_devkit.fsh",
    "xiao-esp32c6": "esp32_devkit.fsh",
    "xiao-esp32c3": "esp32_devkit.fsh",
    "xiao-esp32s3": "esp32_devkit.fsh",
    "sim": "esp32_devkit.fsh",
}


def path(board):
    if board not in BOARDS:
        raise KeyError("unknown board %r (known: %s)" % (board, ", ".join(sorted(BOARDS))))
    return os.path.join(os.path.dirname(__file__), BOARDS[board])


def profile(board):
    return HostProfile.load(path(board))
