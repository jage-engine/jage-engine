"""JAGE's Python surface; see the manual chapter "Python"."""

from __future__ import annotations

import os

from . import _jage
from ._jage import Block as Block
from ._jage import CliResult as CliResult
from ._jage import Color as Color
from ._jage import Commands as Commands
from ._jage import Quat as Quat
from ._jage import Quatd as Quatd
from ._jage import Rng as Rng
from ._jage import JageError as JageError
from ._jage import Simulation as Simulation
from ._jage import Recording as Recording
from ._jage import Recorder as Recorder
from ._jage import Replay as Replay
from ._jage import record_input as record_input
from ._jage import Snapshot as Snapshot
from ._jage import StaleViewError as StaleViewError
from ._jage import ThreadError as ThreadError
from ._jage import Vec2 as Vec2
from ._jage import Vec3 as Vec3
from ._jage import Vec3d as Vec3d
from ._jage import Vec4 as Vec4
from ._jage import View as View
from ._jage import ViewToken as ViewToken
from ._jage import World as World
from ._exports import *  # noqa: F401,F403
from ._jage import format_utc as format_utc
from ._jage import parse_utc as parse_utc
from ._jage import profile as profile
from ._jage import scenarios as scenarios
from ._jage import start as start
from ._jage import stop as stop
from ._jage import version as version
from ._jage import worker_count as worker_count
from ._views import ComponentArray as ComponentArray
from . import cli as cli
from . import modules as modules
from . import types as types

_jage._install_array_factory(ComponentArray.make)
if hasattr(os, "register_at_fork"):
    os.register_at_fork(before=_jage._before_fork, after_in_parent=_jage._after_fork_in_parent)

__version__ = version()
