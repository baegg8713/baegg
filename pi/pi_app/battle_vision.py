"""Read health bars and relate their screen positions to minimap targets."""
from math import dist
from typing import NamedTuple
from .algorithms import lead_cursor


FRAME_SIZE = (1280, 720)
FRAME_CENTER = (640, 360)
DESKTOP_SIZE = (1920, 1080)
PLAYFIELD = (160, 0, 1120, 610)
VIEWPORT_SCALE = (15.5, 16.0)  # Screen pixels per minimap pixel in the white viewport.
ASSOCIATION_RADIUS = 8.0


class HealthBar(NamedTuple):
    rect: tuple[int, int, int, int]
    anchor: tuple[int, int]


class BattleScene(NamedTuple):
    bars: tuple[HealthBar, ...]
    center_overlay: bool = False


class ScreenGroup(NamedTuple):
    center: tuple[float, float]
    position: tuple[float, float]
    bars: tuple[HealthBar, ...]
    association_error: float


def project_target(camera, point):
    return tuple(origin + (target - center) * scale for origin, target, center, scale
                 in zip(FRAME_CENTER, point, camera, VIEWPORT_SCALE))


def desktop_cursor(point):
    return tuple(round(pixel * desktop / frame) for pixel, desktop, frame in zip(point, DESKTOP_SIZE, FRAME_SIZE))


def attack_cursor(own, target, lead_px):
    scales = tuple(desktop / frame for desktop, frame in zip(DESKTOP_SIZE, FRAME_SIZE))
    return lead_cursor(own, target, lead_px, scales, PLAYFIELD)


def in_playfield(point):
    x, y = point
    left, top, right, bottom = PLAYFIELD
    return left <= x < right and top <= y < bottom


def mean_point(points):
    return tuple(sum(axis) / len(axis) for axis in zip(*points))


def observe_battle_scene(frame):
    import cv2
    import numpy as np

    # The result banner indicates the battle view is no longer actionable.
    banner = frame[328:393, 548:732]
    light = (banner.min(axis=2) >= 170) & (banner.max(axis=2) >= 206)
    if np.count_nonzero(light.mean(axis=1) >= .64) >= 32:
        return BattleScene((), True)

    left, top, right, bottom = PLAYFIELD
    roi = frame[top:bottom, left:right]
    hsv = cv2.cvtColor(roi, cv2.COLOR_BGR2HSV)
    warm = cv2.inRange(hsv, (0, 135, 130), (19, 255, 255))
    warm |= cv2.inRange(hsv, (173, 155, 130), (179, 255, 255))
    warm = cv2.morphologyEx(warm, cv2.MORPH_CLOSE, np.ones((1, 3), np.uint8))
    horizontal = np.ones((1, 13), np.uint8)
    warm = cv2.morphologyEx(warm, cv2.MORPH_OPEN, horizontal)
    _, _, stats, _ = cv2.connectedComponentsWithStats(warm, connectivity=8)
    blue = cv2.inRange(hsv, (94, 44, 118), (128, 215, 255))
    blue = cv2.morphologyEx(blue, cv2.MORPH_CLOSE, np.ones((1, 5), np.uint8))
    bars = []
    for x, y, w, h, area in stats[1:]:
        if (x <= 1 or x + w >= roi.shape[1] - 1
                or not (15 <= w <= 137 and 2 <= h <= 10 and area >= w * h * .65)):
            continue
        start = max(0, x - 5)
        stop = min(blue.shape[1], x + 138)
        stripe = blue[y + h:y + h + 6, start:stop]
        if not stripe.size:
            continue
        local_start = x - start
        overlap = np.count_nonzero(stripe[:, local_start:local_start + w], axis=1)
        row = stripe[int(np.argmax(overlap))]
        if overlap.max() < max(11, w * .52):
            continue
        # The lower stripe often retains the full width after the upper one
        # loses fill. Bound it near the same left edge to avoid adjacent bars.
        edges = np.flatnonzero(np.diff(np.r_[False, row > 0, False]))
        width_limit = min(139, w + 18) if w >= 80 else 139
        runs = [(a, b) for a, b in zip(edges[::2], edges[1::2])
                if abs(a - local_start) <= 6 and b - a <= width_limit]
        width = int(max(w, max((b - a for a, b in runs), default=0)))
        if width < 37:
            continue
        x, y, h = int(x) + left, int(y) + top, int(h)
        # The ground point is below the bar. Scaling its offset by bar width
        # accommodates the two bar sizes in the supplied captures.
        foot = (x + width // 2, y + h + round(width * 1.16))
        if in_playfield(foot):
            bars.append(HealthBar((x, y, width, h), foot))
    return BattleScene(tuple(bars))


def visible_enemy_group(scene, camera, group_points, excluded):
    """Associate visible health bars with the active enemy group and average their ground points."""
    if scene is None or scene.center_overlay or not group_points:
        return None
    matches = []
    for bar in scene.bars:
        if not in_playfield(bar.anchor):
            continue
        point = tuple(position + (pixel - origin) / scale for position, pixel, origin, scale
                      in zip(camera, bar.anchor, FRAME_CENTER, VIEWPORT_SCALE))
        error = min(dist(point, dot) for dot in group_points)
        if error <= ASSOCIATION_RADIUS and all(dist(point, dot) > error + 1.2 for dot in excluded):
            matches.append((bar, point, error))
    if not matches:
        return None

    bars, points, errors = zip(*matches)
    return ScreenGroup(mean_point([bar.anchor for bar in bars]), mean_point(points), bars, sum(errors) / len(errors))
