"""The schema types of each module: jage.modules.<module>.<Type>."""

import sys as _sys

from .._jage import modules as _modules
from .._jage.modules import *  # noqa: F401,F403

for _name in dir(_modules):
    if not _name.startswith("_"):
        _sys.modules[f"{__name__}.{_name}"] = getattr(_modules, _name)
