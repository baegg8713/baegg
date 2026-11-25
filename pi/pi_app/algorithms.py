"""Pure targeting calculations, with the native implementation on a built Pi."""
import ctypes as ct
from math import dist, hypot
import os
from pathlib import Path


_pair = ct.c_double * 2
_bounds = ct.c_double * 4
_pixels = ct.c_int * 2
_directory = Path(__file__).resolve().parents[1] / 'native' / 'build'
_default_library = _directory / ('pi_decision.dll' if os.name == 'nt' else 'libpi_decision.so')
_override = os.environ.get('PI_DECISION_LIBRARY')
_native = ct.CDLL(str(_override or _default_library)) if _override or _default_library.is_file() else None

if _native:
    _double_ptr = ct.POINTER(ct.c_double)
    _native.pi_nearest.argtypes = (_double_ptr, _double_ptr, ct.c_size_t)
    _native.pi_nearest.restype = ct.c_size_t
    _native.pi_attack_cursor.argtypes = (_double_ptr, _double_ptr, ct.c_double, _double_ptr, _double_ptr,
                                        ct.POINTER(ct.c_int))
    _native.pi_attack_cursor.restype = None


def nearest_index(origin, candidates):
    """Return the index of the nearest (x, y, secondary rank) candidate."""
    if not candidates:
        return None
    if _native:
        rows = (ct.c_double * (3 * len(candidates)))(*(value for row in candidates for value in row))
        return _native.pi_nearest(_pair(*origin), rows, len(candidates))
    return min(range(len(candidates)), key=lambda i: (dist(origin, candidates[i][:2]), candidates[i][2]))


def lead_cursor(own, target, lead, scales, bounds):
    """Move toward our formation using desktop pixels, capped to the segment and viewport."""
    if _native:
        output = _pixels()
        _native.pi_attack_cursor(_pair(*own), _pair(*target), lead, _pair(*scales), _bounds(*bounds), output)
        return tuple(output)
    vector = tuple(a - b for a, b in zip(own, target))
    distance = hypot(*(delta * scale for delta, scale in zip(vector, scales)))
    fraction = min(1, lead / distance) if distance else 0
    for pixel, delta, low, high, scale in zip(target, vector, bounds[:2], bounds[2:], scales):
        if delta:
            edge = high - 1 / scale if delta > 0 else low
            fraction = min(fraction, (edge - pixel) / delta)
    return tuple(round((pixel + delta * fraction) * scale) for pixel, delta, scale in zip(target, vector, scales))
