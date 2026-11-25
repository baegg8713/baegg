#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""거상 미니맵 JPG/PNG 단일 프레임 패턴 감지 (1280x720 전용).

출력:
  me: 12, other: 3,6,9
  이상패턴

동작 기준: 흰 테두리로 me를 정하고, 검은 마름모 내의 색상 점 묶음으로 other 판별.
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass
from itertools import combinations
from pathlib import Path
import sys
from time import perf_counter

import cv2
import numpy as np

# 전체 화면 내 크롭 사각형: 좌상단 포함, 우하단 제외
CROP_X1, CROP_Y1, CROP_X2, CROP_Y2 = 160, 610, 365, 720
# At the rightmost camera position the white rectangle extends past the pattern crop.
CAMERA_X2 = 379
# Full viewport height at 1280×720, used only where the physical frame clips its bottom.
VIEWPORT_HEIGHT = 45
# 크롭된 205x110 이미지에서 각 방향의 점 묶음 중심 (제공된 샘플 기준)
SLOTS = {3: (176, 61), 6: (117, 86), 9: (59, 61), 12: (117, 31)}
SLOT_ORDER = (3, 6, 9, 12)
# 마름모 내부 추출용 다각형 (테두리의 잡음 제외)
DIAMOND = np.array([[117, 18], [195, 61], [117, 103], [39, 61]], np.int32)
ALLOWED = {
    (me, tuple(others))
    for me in SLOT_ORDER
    for others in combinations([d for d in SLOT_ORDER if d != me], 2)
}


@dataclass
class Detection:
    me: int | None
    others: list[int]
    reason: str
    white_lines: list[tuple[int, int, int, int]]
    clusters: list[tuple[float, float, int]]
    box_sides: dict[int, set[str]]

    @property
    def valid(self) -> bool:
        return self.me is not None and (self.me, tuple(self.others)) in ALLOWED and not self.reason

    def output(self) -> str:
        return f"me: {self.me}, other: {','.join(map(str, self.others))}" if self.valid else "이상패턴"


def direction_at(x: float, y: float) -> int | None:
    """마름모의 가로/세로 비율을 보정해 중심에서 본 방향을 구한다."""
    dx, dy = (x - 117) / 78, (y - 61) / 43
    if max(abs(dx), abs(dy)) < 0.35:
        return None
    if abs(dx) > abs(dy):
        return 3 if dx > 0 else 9
    return 6 if dy > 0 else 12


def find_white_boxes(roi: np.ndarray) -> list[tuple[tuple[int, int, int, int], set[str]]]:
    """실제 흰 선의 위치에서 약 60x40 박스를 찾는다. 우측/하단 잘림 허용."""
    low, high = roi.min(axis=2), roi.max(axis=2)
    white = np.uint8((low >= 130) & ((high.astype(np.int16) - low) <= 55)) * 255
    white = cv2.morphologyEx(white, cv2.MORPH_CLOSE, np.ones((3, 3), np.uint8))
    horizontal = cv2.morphologyEx(white, cv2.MORPH_OPEN, np.ones((1, 22), np.uint8))
    vertical = cv2.morphologyEx(white, cv2.MORPH_OPEN, np.ones((20, 1), np.uint8))
    lines = cv2.morphologyEx(horizontal | vertical, cv2.MORPH_CLOSE,
                             np.ones((5, 5), np.uint8))
    _, _, stats, _ = cv2.connectedComponentsWithStats(lines, 8)
    boxes = []
    height, width = white.shape
    for px, py, pw, ph, _ in stats[1:]:
        x, y, w, h = map(int, (px, py, pw, ph))
        if not (45 <= w <= 70 and 30 <= h <= 50):
            continue
        # 닫힘 연산으로 생긴 형태가 아니라 실제 흰 선이 3변 이상인지 확인.
        sides = set()
        for name, edge in (
            ('top', white[max(0, y - 1):min(height, y + 3), x + 3:x + w - 3]),
            ('bottom', white[max(0, y + h - 3):min(height, y + h + 1), x + 3:x + w - 3]),
            ('left', white[y + 3:y + h - 3, max(0, x - 1):min(width, x + 3)].T),
            ('right', white[y + 3:y + h - 3, max(0, x + w - 3):min(width, x + w + 1)].T),
        ):
            if edge.size and np.count_nonzero(np.any(edge > 0, axis=0)) >= edge.shape[1] * 0.55:
                sides.add(name)
        if sides == {'top', 'left', 'right'}:
            # Nearby unit dots can join a vertical edge and stretch the
            # component below the real bottom. Look for the closing line near
            # the normal viewport height instead of using the inflated bounds.
            expected = y + VIEWPORT_HEIGHT - 1
            first = max(y, expected - 3)
            band = horizontal[first:min(height, expected + 4), x + 3:x + w - 3]
            if band.size:
                rows = np.flatnonzero(np.count_nonzero(band, axis=1) >= band.shape[1] * .55)
                if rows.size:
                    h = first + int(np.median(rows)) - y + 1
                    sides.add('bottom')
        if len(sides) >= 3:
            boxes.append(((x, y, w, h), sides))
    return boxes


def detect_white_box(roi: np.ndarray) -> tuple[int | None, list, dict]:
    boxes = find_white_boxes(roi)
    scores: dict[int, set[str]] = {d: set() for d in SLOT_ORDER}
    lines = []
    for (x, y, w, h), sides in boxes:
        direction = direction_at(x + (w - 1) / 2, y + (h - 1) / 2)
        if direction is not None:
            scores[direction].update(sides)
        lines.extend([(x, y, x + w - 1, y), (x, y + h - 1, x + w - 1, y + h - 1),
                      (x, y, x, y + h - 1), (x + w - 1, y, x + w - 1, y + h - 1)])
    # 같은 방향에 박스가 두 개 있어도 이상패턴으로 처리.
    if len(boxes) != 1:
        return None, lines, scores
    (x, y, w, h), _ = boxes[0]
    return direction_at(x + (w - 1) / 2, y + (h - 1) / 2), lines, scores


def diamond_mask(roi: np.ndarray) -> np.ndarray:
    """검은 배경의 윤곽을 찾아 압축 잡음이 있는 마름모 장식 테두리를 제외한다."""
    search = np.zeros(roi.shape[:2], np.uint8)
    cv2.fillConvexPoly(search, DIAMOND, 255)
    black = search & (np.uint8(roi.max(axis=2) < 18) * 255)
    n, labels, stats, _ = cv2.connectedComponentsWithStats(black, 8)
    # 흰 박스가 검은 배경을 나누어도 모든 큰 조각을 사용한다.
    fragments = [i for i in range(1, n) if stats[i, cv2.CC_STAT_AREA] >= 80]
    if not fragments or sum(int(stats[i, cv2.CC_STAT_AREA]) for i in fragments) < 1500:
        return np.zeros_like(search)
    black = np.uint8(np.isin(labels, fragments)) * 255
    contours, _ = cv2.findContours(black, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_SIMPLE)
    hull = cv2.convexHull(np.concatenate(contours))
    mask = np.zeros_like(search)
    cv2.fillConvexPoly(mask, hull, 255)
    return cv2.erode(mask, np.ones((5, 5), np.uint8))


def dot_mask(roi: np.ndarray) -> np.ndarray:
    """검은 바탕에 대한 밝기 차이로 점을 분리한다. 어두운 청색/적색도 포함."""
    return np.uint8(roi.max(axis=2) >= 22) * 255


def count_point_blobs(mask: np.ndarray) -> tuple[int, int]:
    """디버그용 연결 점 개수. 붙은 점을 정확한 병력 수로 해석하지 않는다."""
    _, _, stats, _ = cv2.connectedComponentsWithStats(mask, 8)
    return sum(1 <= int(s[4]) <= 64 for s in stats[1:]), int(np.count_nonzero(mask))


def detect_other_clusters(roi: np.ndarray, me: int) -> tuple[list[int], list[tuple[float, float, int]]]:
    boxes = find_white_boxes(roi)
    if len(boxes) != 1:
        return [], [(-1.0, -1.0, -1)]
    (x, y, w, h), _ = boxes[0]
    dots = cv2.bitwise_and(dot_mask(roi), diamond_mask(roi))
    # 흰 테두리 밖으로 번진 회색 JPEG 픽셀을 제거하고 인접한 유색 점은 남긴다.
    border = np.zeros_like(dots)
    cv2.rectangle(border, (x, y), (x + w - 1, y + h - 1), 255, 5)
    low, high = roi.min(axis=2), roi.max(axis=2)
    chroma = high.astype(np.int16) - low
    dots[(border > 0) & ((chroma <= 7) | ((low >= 70) & (chroma < 35)))] = 0
    # 고정 슬롯이 아니라 실제 검출한 흰 박스 내부를 제외한다.
    dots[y:y + h, x:x + w] = 0

    # JPEG에서 점이 합쳐지거나 갈라지므로 정확한 점 개수 대신
    # 8~12개 점군의 공간적 분포와 전체 밝은 픽셀 수로 부대를 찾는다.
    expanded = cv2.dilate(dots, cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (9, 9)))
    n, labels, _, _ = cv2.connectedComponentsWithStats(expanded, 8)
    others, clusters = [], []
    invalid = False
    for i in range(1, n):
        ys, xs = np.nonzero((labels == i) & (dots > 0))
        if len(xs) < 12 or np.ptp(xs) < 6 or np.ptp(ys) < 4:
            continue
        cx, cy = float(xs.mean()), float(ys.mean())
        # JPEG 잔상이 길고 얇은 선으로 남으면 부대가 아니라 박스 테두리다.
        if (np.ptp(xs) > 40 and np.ptp(ys) <= 6
                and min(abs(cy - y), abs(cy - (y + h - 1))) <= 4):
            continue
        if (np.ptp(ys) > 28 and np.ptp(xs) <= 6
                and min(abs(cx - x), abs(cx - (x + w - 1))) <= 4):
            continue
        direction = direction_at(cx, cy)
        # 흰 박스 경계 밖으로 조금 나온 me 부대의 점을 다른 부대로 세지 않는다.
        if direction == me and x - 8 <= cx <= x + w + 7 and y - 8 <= cy <= y + h + 7:
            continue
        local = np.uint8((labels == i) & (dots > 0)) * 255
        count, _ = count_point_blobs(local)
        clusters.append((cx, cy, count))
        # 전체를 탐색한 뒤 방향을 확인한다. 슬롯 밖의 부대도 이상 검출에 포함.
        if direction is None:
            invalid = True
            continue
        sx, sy = SLOTS[direction]
        if (abs(cx - sx) > 23 or abs(cy - sy) > 17 or np.ptp(xs) > 40
                or np.ptp(ys) > 30 or direction == me or direction in others):
            invalid = True
        others.append(direction)
    if len(clusters) > 3 or invalid:
        clusters.append((-1.0, -1.0, -1))
    return sorted(others), clusters


def analyze(img: np.ndarray) -> tuple[Detection, np.ndarray]:
    if img is None or img.shape != (720, 1280, 3):
        return Detection(None, [], '입력 이미지 해상도가 1280x720이 아님', [], [], {}), np.zeros((110, 205, 3), np.uint8)
    roi = img[CROP_Y1:CROP_Y2, CROP_X1:CAMERA_X2].copy()
    me, lines, sides = detect_white_box(roi)
    if me is None:
        return Detection(None, [], '흰 박스가 없거나 여러 개임', lines, [], sides), roi
    others, clusters = detect_other_clusters(roi, me)
    invalid = any(c[2] == -1 for c in clusters)
    reason = ''
    if invalid:
        reason = '상대 부대 방향이 어긋나거나 중복되어 3부대 배치를 확인할 수 없음'
    elif (me, tuple(others)) not in ALLOWED:
        reason = f'아군 포함 {1 + len(others)}부대 감지 · 3부대 필요'
    return Detection(me, others, reason, lines, clusters, sides), roi


def observe_camera(roi, *, dim_directions=()):
    """Read the viewport and individual colored dots, including inside it."""
    boxes = find_white_boxes(roi)
    center = None
    if len(boxes) == 1:
        (x, y, w, h), sides = boxes[0]
        if len(sides) == 4 or (62 <= w <= 66 and 43 <= h <= 47):
            center = (x + (w - 1) / 2, y + (h - 1) / 2)
        elif sides == {'top', 'left', 'right'} and y + h == roi.shape[0] and h <= VIEWPORT_HEIGHT:
            center = (x + (w - 1) / 2, y + (VIEWPORT_HEIGHT - 1) / 2)
    low, high = roi.min(axis=2), roi.max(axis=2)
    chroma = high.astype(np.int16) - low
    # Resizing and JPEG chroma subsampling make pale cyan units nearly white.
    colored = ((high >= 35) & (chroma >= 24)) | ((high >= 100) & (chroma >= 8))
    interior = np.uint8(diamond_mask(roi) > 0)
    mask = np.uint8(colored) & interior
    # The saturation test removes white without erasing nearby colored units.
    _, _, stats, centroids = cv2.connectedComponentsWithStats(mask, connectivity=8)
    groups = {}
    for stat, (px, py) in zip(stats[1:], centroids[1:]):
        if not 2 <= stat[cv2.CC_STAT_AREA] <= 64:
            continue
        direction = direction_at(px, py)
        groups.setdefault(direction, []).append((float(px), float(py)))
    missing = set(dim_directions) - groups.keys()
    if missing and len(boxes) == 1:
        # Dark formations can still have enough contrast against the black map.
        dim = dot_mask(roi) & interior
        (x, y, w, h), _ = boxes[0]
        cv2.rectangle(dim, (x, y), (x + w - 1, y + h - 1), 0, 3)
        _, _, stats, centroids = cv2.connectedComponentsWithStats(dim, connectivity=8)
        for stat, (px, py) in zip(stats[1:], centroids[1:]):
            direction = direction_at(px, py)
            area = stat[cv2.CC_STAT_AREA]
            # Resizing can join a whole formation into one compact patch.
            compact_group = (64 < area <= 256 and stat[cv2.CC_STAT_WIDTH] <= 32
                             and stat[cv2.CC_STAT_HEIGHT] <= 24)
            if direction in missing and (2 <= area <= 64 or compact_group):
                groups.setdefault(direction, []).append((float(px), float(py)))
    return center, groups


def debug_image(roi: np.ndarray, det: Detection, output_path: Path) -> None:
    annotated = roi.copy()
    cv2.polylines(annotated, [DIAMOND], True, (75, 75, 75), 1)
    for (x, y, w, h), _ in find_white_boxes(roi):
        cv2.rectangle(annotated, (x, y), (x + w - 1, y + h - 1), (0, 255, 0), 1)
    for d, (x, y) in SLOTS.items():
        color = (0, 210, 0) if d == det.me else ((0, 180, 255) if d in det.others else (110, 110, 110))
        cv2.circle(annotated, (x, y), 15, color, 1)
        cv2.putText(annotated, str(d), (x - 7, y - 15), cv2.FONT_HERSHEY_SIMPLEX, 0.38, color, 1)
    for x, y, n in det.clusters:
        if n >= 0:
            cv2.circle(annotated, (round(x), round(y)), 2, (0, 255, 255), -1)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    encoded = cv2.imencode('.png', cv2.resize(annotated, None, fx=4, fy=4, interpolation=cv2.INTER_NEAREST))[1]
    encoded.tofile(str(output_path))


def main() -> int:
    parser = argparse.ArgumentParser(description='거상 미니맵 3부대 패턴 분류 (1280x720 JPG/PNG)')
    parser.add_argument('image', type=Path, help='입력 JPG/PNG 이미지 파일')
    parser.add_argument('--debug', type=Path, help='방향/부대 표시 디버그 이미지 PNG 저장 경로')
    parser.add_argument('--verbose', action='store_true', help='이상패턴 원인 출력(stderr)')
    args = parser.parse_args()
    started = perf_counter()
    try:
        data = np.fromfile(str(args.image), dtype=np.uint8)  # Windows 한글 경로 지원
        img = cv2.imdecode(data, cv2.IMREAD_COLOR)
    except (OSError, ValueError, cv2.error):
        img = None
    loaded = perf_counter()
    det, roi = analyze(img)
    analyzed = perf_counter()
    print(det.output())
    finished = perf_counter()
    print(
        f'소요 시간: 이미지 로드 {(loaded - started) * 1000:.3f} ms | '
        f'분석 {(analyzed - loaded) * 1000:.3f} ms | '
        f'전체(결과 출력 포함) {(finished - started) * 1000:.3f} ms',
        file=sys.stderr,
    )
    if args.verbose:
        print('분석:', det.reason or '정상', file=sys.stderr)
        print('테두리:', {d: sorted(v) for d, v in det.box_sides.items() if v}, file=sys.stderr)
        print('점군:', [(round(x, 1), round(y, 1), n) for x, y, n in det.clusters], file=sys.stderr)
    if args.debug:
        debug_image(roi, det, args.debug)
    return 0 if det.valid else 1


if __name__ == '__main__':
    raise SystemExit(main())
