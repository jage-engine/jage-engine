"""NumPy arrays over chunk memory that raise StaleViewError once their view ended."""

from __future__ import annotations

from collections.abc import Callable
from typing import Any

import numpy as np

from . import _jage

__all__ = ["ComponentArray"]


def _check(obj: object) -> None:
    token = getattr(obj, "_jage_token", None)
    if token is not None and not token.valid:
        raise _jage.StaleViewError(token.reason)


def _plain(obj: Any) -> Any:
    if isinstance(obj, ComponentArray):
        _check(obj)
        return np.ndarray.view(obj, np.ndarray)
    if isinstance(obj, tuple):
        return tuple(_plain(o) for o in obj)
    return obj


class ComponentArray(np.ndarray[Any, np.dtype[Any]]):
    """A NumPy array over chunk memory, valid until the next step boundary of its world."""

    __slots__ = ("_jage_token",)
    _jage_token: _jage.ViewToken | None

    @staticmethod
    def make(token: _jage.ViewToken, pin: Any, dtype: Any, shape: tuple[int, ...], offset: int,
             strides: tuple[int, ...]) -> ComponentArray:
        array = np.ndarray.__new__(ComponentArray, shape, dtype, pin, offset, strides)  # positional: the faster call
        array._jage_token = token
        return array

    def __array_finalize__(self, obj: Any) -> None:
        if obj is not None and self.base is not None:
            self._jage_token = getattr(obj, "_jage_token", None)
        else:
            self._jage_token = None

    @property
    def jage_valid(self) -> bool:
        """False once the view's world passed a step boundary, changed its structure or was destroyed."""
        token = getattr(self, "_jage_token", None)
        return token is None or token.valid

    def __getitem__(self, key: Any) -> Any:
        _check(self)
        return super().__getitem__(key)

    def __setitem__(self, key: Any, value: Any) -> None:
        _check(self)
        super().__setitem__(key, value)  # type: ignore[no-untyped-call,unused-ignore]

    def __array_ufunc__(self, ufunc: np.ufunc, method: str, *inputs: Any, out: Any = None, **kwargs: Any) -> Any:
        args = tuple(_plain(x) for x in inputs)
        if out is not None:
            kwargs["out"] = _plain(out)
        result = getattr(ufunc, method)(*args, **kwargs)
        if out is not None:
            return out[0] if isinstance(out, tuple) and len(out) == 1 else out
        return result

    def __array_function__(self, func: Any, types: Any, args: Any, kwargs: Any) -> Any:
        def visit(x: Any) -> None:
            if isinstance(x, ComponentArray):
                _check(x)
            elif isinstance(x, (list, tuple)):
                for y in x:
                    visit(y)

        visit(args)
        visit(tuple(kwargs.values()))
        return super().__array_function__(func, types, args, kwargs)

    def view(self, *args: Any, **kwargs: Any) -> Any:
        _check(self)
        return super().view(*args, **kwargs)

    def __dlpack__(self, *args: Any, **kwargs: Any) -> Any:
        # A tensor outlives the view's epoch and writes without stamping versions: only copies leave, from read views.
        _check(self)
        if self.flags.writeable:
            raise BufferError("jage: a write view's array has no DLPack export; export a read view's copy (copy=True)")
        if kwargs.pop("copy", None) is not True:
            raise BufferError("jage: a view's array has no zero-copy DLPack export; export a copy (copy=True)")
        return np.ndarray.__dlpack__(np.ndarray.copy(self), *args, **kwargs)



def _checked(name: str) -> Callable[..., Any]:
    base = getattr(np.ndarray, name)

    def method(self: ComponentArray, *args: Any, **kwargs: Any) -> Any:
        _check(self)
        return base(self, *args, **kwargs)

    method.__name__ = name
    method.__doc__ = base.__doc__
    return method


_PROTOCOLS = ("__len__", "__iter__", "__contains__", "__bool__", "__float__", "__int__", "__index__", "__complex__",
              "__repr__", "__str__", "__format__", "__copy__", "__deepcopy__", "__reduce__", "__reduce_ex__",
              "__array__", "__dlpack_device__", "__buffer__", "__delitem__")
_SKIP = {"view", "__dlpack__", "__array_finalize__", "__array_ufunc__", "__array_function__"}
for _name in _PROTOCOLS + tuple(n for n in dir(np.ndarray) if not n.startswith("_")):
    if _name in _SKIP or not hasattr(np.ndarray, _name):
        continue
    if callable(getattr(np.ndarray, _name)) and _name not in ComponentArray.__dict__:
        setattr(ComponentArray, _name, _checked(_name))
del _name


def _checked_property(name: str) -> property:
    base = getattr(np.ndarray, name)

    def get(self: ComponentArray) -> Any:
        _check(self)
        return base.__get__(self)

    def put(self: ComponentArray, value: Any) -> None:
        _check(self)
        base.__set__(self, value)

    return property(get, put, None, base.__doc__)


for _prop in ("flat", "data", "ctypes", "T", "mT", "real", "imag"):
    if hasattr(np.ndarray, _prop):
        setattr(ComponentArray, _prop, _checked_property(_prop))
del _prop
