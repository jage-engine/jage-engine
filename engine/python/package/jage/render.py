"""The project's render settings (quality keys) and camera cuts; absent in the server profile."""

from ._jage import World
from ._jage.render import *  # noqa: F401,F403
from .types import Camera


def cut_camera(world: World, camera: int) -> None:
    """A camera cut: the next frame of this camera takes nothing from the picture before."""
    value = world.get(camera, Camera)
    if value is None:
        raise ValueError(f"entity {camera} has no Camera")
    value.history_epoch = (value.history_epoch + 1) & 0xFFFFFFFF
    world.set(camera, value)
