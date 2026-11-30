#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""거상 전투 미니맵을 1280x720 단일 프레임(JPG/PNG)에서 판독하는 OpenCV 함수 모음과 명령줄 도구.

계층: 순수 계산(영상 판독). 상태·스레드·I/O 없이 BGR 배열을 받아 값을 돌려준다(main·debug_image 만 파일 I/O).
- pi_app/frame_analysis.py 의 classify_battle_frame 이 수신 JPEG 를 디코딩한 뒤
  `analyze`(진입 패턴: me·other 판별)와 `observe_camera`(흰 사각형 중앙·개별 점 추적)를 부른다.
- 단독 실행하면 이미지 한 장을 분류해 표준 출력에 결과를 찍는다(종료 코드 0=정상 패턴, 1=이상패턴).

출력 예:
  me: 12, other: 3,6
  이상패턴

판독 기준: 흰 테두리 사각형(화면 시점)이 놓인 방향으로 me 를 정하고,
검은 마름모 안의 색 점 묶음이 놓인 방향으로 other 를 정한다. 방향은 시계 방향 3·6·9·12 로 부른다.
좌표는 모두 미니맵 ROI 기준 픽셀이다(전체 프레임의 (CROP_X1, CROP_Y1) 이 ROI 의 (0, 0)). 세부는 BATTLE_VISION.md.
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

# CROP_X1·CROP_Y1·CROP_X2·CROP_Y2 는 1280x720 전체 프레임에서 미니맵 패턴 영역의 사각형입니다(좌상단 포함, 우하단 제외, 픽셀).
# 송신기가 1920x1080 을 1280x720 으로 줄여 보내고 미니맵 위치가 고정이라 상수로 둔다. 게임 창 배치가 바뀌면 어긋난다.
# CROP_X2(205px 폭)는 처음 패턴 영역의 오른쪽 끝이고, 실제 잘라 쓰는 오른쪽 끝은 CAMERA_X2 다.
CROP_X1, CROP_Y1, CROP_X2, CROP_Y2 = 160, 610, 365, 720
# CAMERA_X2 는 실제로 ROI 를 자르는 오른쪽 끝 x(배타, 폭 219px)입니다.
# 카메라가 가장 오른쪽에 있을 때 흰 사각형이 패턴 영역(CROP_X2) 밖까지 나가므로 오른쪽을 넓혔다.
CAMERA_X2 = 379
# VIEWPORT_HEIGHT 는 1280x720 에서 흰 시점 사각형의 원래 높이(픽셀)입니다.
# 화면 하단에서 사각형 아래 변이 잘렸을 때 중앙·아래 변 위치를 추정하는 데만 쓴다.
VIEWPORT_HEIGHT = 45
# SLOTS 는 ROI 좌표에서 방향별(3·6·9·12시) 부대 점 묶음의 기준 중심입니다(제공된 샘플에서 잰 값).
# 검출한 점 묶음이 이 위치에서 크게 벗어나면 정상 배치가 아닌 것으로 본다. ROI 왼쪽·위가 같아 219px 폭에서도 그대로 유효하다.
SLOTS = {3: (176, 61), 6: (117, 86), 9: (59, 61), 12: (117, 31)}
# SLOT_ORDER 는 방향을 다루는 고정 순서(3 → 6 → 9 → 12)입니다.
# 패턴 번호(ALLOWED 정렬 순)와 처리 순서를 결정적으로 만들기 위해 둔다.
SLOT_ORDER = (3, 6, 9, 12)
# DIAMOND 는 ROI 안 미니맵 마름모 내부를 찾을 탐색 다각형(꼭짓점 ROI 좌표)입니다.
# 마름모의 장식 테두리 잡음을 점으로 세지 않도록 검은 내부만 고르는 출발 영역이다. 중심 (117, 61), 반폭 78, 반높이 43.
DIAMOND = np.array([[117, 18], [195, 61], [117, 103], [39, 61]], np.int32)
# ALLOWED 는 인정하는 (me, others) 배치 집합입니다. me 한 방향과 나머지 세 방향 중 두 방향이라 4x3 = 12가지다.
# 아군 포함 정확히 3부대가 보이는 진입 화면만 정상 패턴으로 받기 위한 화이트리스트다. sorted(ALLOWED) 순서가 패턴 번호(1부터)다.
ALLOWED = {
    (me, tuple(others))
    for me in SLOT_ORDER
    for others in combinations([d for d in SLOT_ORDER if d != me], 2)
}


@dataclass
class Detection:
    """Detection 은 진입 패턴 판독 한 번의 결과(me·others·이상 사유·디버그 재료)입니다.
    정상 여부와 원인, 디버그 그림에 필요한 값을 한 묶음으로 돌려주려고 둔다.
    reason 이 빈 문자열이면 이상 사유가 없다는 뜻이다. clusters 에 (-1, -1, -1) 이 있으면 이상 표식이다.
    """
    me: int | None
    others: list[int]
    reason: str
    white_lines: list[tuple[int, int, int, int]]
    clusters: list[tuple[float, float, int]]
    box_sides: dict[int, set[str]]

    @property
    def valid(self) -> bool:
        """valid 는 me 가 있고 (me, others) 가 ALLOWED 에 있으며 이상 사유가 없는지 돌려줍니다.
        세 조건 중 하나만 봐서는 중복 방향·슬롯 밖 부대 같은 이상을 놓치므로 모두 확인한다.
        """
        return self.me is not None and (self.me, tuple(self.others)) in ALLOWED and not self.reason

    def output(self) -> str:
        """output 은 명령줄 출력 한 줄("me: 12, other: 3,6" 또는 "이상패턴")을 만듭니다.
        다른 스크립트가 표준 출력을 그대로 파싱할 수 있게 형식을 고정한다.
        """
        return f"me: {self.me}, other: {','.join(map(str, self.others))}" if self.valid else "이상패턴"


def direction_at(x: float, y: float) -> int | None:
    """direction_at 은 ROI 좌표 (x, y) 가 마름모 중심에서 본 3·6·9·12시 중 어느 방향인지 돌려줍니다.
    마름모가 가로로 길어(반폭 78, 반높이 43) 그대로 비교하면 3·9시(좌우) 쪽이 넓게 잡히므로 각 축을 반지름으로 나눠 정규화한다.
    정규화 거리 0.35 미만(중심 근처)은 방향을 정할 수 없어 None 이다.
    """
    dx, dy = (x - 117) / 78, (y - 61) / 43
    if max(abs(dx), abs(dy)) < 0.35:
        return None
    if abs(dx) > abs(dy):
        return 3 if dx > 0 else 9
    return 6 if dy > 0 else 12


def find_white_boxes(roi: np.ndarray) -> list[tuple[tuple[int, int, int, int], set[str]]]:
    """find_white_boxes 는 ROI 에서 흰 시점 사각형 후보(약 60x40)를 찾아 ((x, y, w, h), 확인된 변 이름 집합) 목록을 돌려줍니다.
    닫힘 연산이 점들을 이어 만든 가짜 사각형을 버리려고, 후보마다 실제 흰 선이 있는 변을 따로 확인해 3변 이상만 남긴다.
    오른쪽·아래가 ROI 경계에서 잘린 사각형도 허용한다. 흰색: 세 채널 최솟값 >= 130, 채널 차 <= 55.
    """
    low, high = roi.min(axis=2), roi.max(axis=2)
    white = np.uint8((low >= 130) & ((high.astype(np.int16) - low) <= 55)) * 255
    white = cv2.morphologyEx(white, cv2.MORPH_CLOSE, np.ones((3, 3), np.uint8))
    # 가로 22px·세로 20px 이상 이어진 선만 남겨 점·글자 같은 작은 흰 잡음을 지운다.
    horizontal = cv2.morphologyEx(white, cv2.MORPH_OPEN, np.ones((1, 22), np.uint8))
    vertical = cv2.morphologyEx(white, cv2.MORPH_OPEN, np.ones((20, 1), np.uint8))
    lines = cv2.morphologyEx(horizontal | vertical, cv2.MORPH_CLOSE,
                             np.ones((5, 5), np.uint8))
    _, _, stats, _ = cv2.connectedComponentsWithStats(lines, 8)
    boxes = []
    height, width = white.shape
    for px, py, pw, ph, _ in stats[1:]:
        x, y, w, h = map(int, (px, py, pw, ph))
        # 시점 사각형 크기(약 64x45)에서 크게 벗어난 연결 성분은 버린다.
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
            # 변 길이의 55% 이상 열에서 흰 픽셀이 보이면 그 변이 있다고 본다(JPEG 로 끊긴 선 허용).
            if edge.size and np.count_nonzero(np.any(edge > 0, axis=0)) >= edge.shape[1] * 0.55:
                sides.add(name)
        if sides == {'top', 'left', 'right'}:
            # 근처 부대 점이 세로 변에 붙으면 연결 성분이 실제 아래 변보다 길어진다.
            # 부풀려진 경계 대신 정상 높이(VIEWPORT_HEIGHT) 근처 -3..+3 행에서 아래 변을 다시 찾는다.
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
    """detect_white_box 는 흰 사각형이 놓인 방향(me)과 디버그용 선 목록·방향별 확인 변을 돌려줍니다.
    사각형이 정확히 하나일 때만 me 를 정한다. 둘 이상이면 어느 쪽이 내 시점인지 알 수 없기 때문이다.
    반환: (me 또는 None, 사각형 네 변 선분 목록, {방향: 확인된 변 이름 집합}).
    """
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
    """diamond_mask 는 미니맵 마름모의 검은 내부를 나타내는 마스크(255=내부)를 돌려줍니다.
    JPEG 압축 잡음이 있는 장식 테두리의 밝은 픽셀을 부대 점으로 세지 않도록, 실제 검은 배경의 볼록 껍질 안쪽만 남긴다.
    검은색: 최대 채널 < 18. 80px 미만 조각은 버리고, 합이 1500px 미만이면 미니맵이 아닌 것으로 보고 빈 마스크를 준다.
    마지막 5x5 침식으로 경계 1~2px 을 더 깎는다.
    """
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
    """dot_mask 는 검은 바탕보다 밝은 픽셀(최대 채널 >= 22)을 점 후보로 표시한 마스크를 돌려줍니다.
    채도 조건 없이 밝기만 보므로 어두운 청색·적색 부대 점도 놓치지 않는다(대신 흰·회색 잡음도 들어오므로 호출자가 거른다).
    """
    return np.uint8(roi.max(axis=2) >= 22) * 255


def count_point_blobs(mask: np.ndarray) -> tuple[int, int]:
    """count_point_blobs 는 마스크의 연결 점 개수(면적 1~64px)와 전체 점 픽셀 수를 돌려줍니다.
    디버그 표시용이다. JPEG 에서 점이 붙거나 갈라지므로 이 값을 정확한 병력 수로 해석하지 않는다.
    """
    _, _, stats, _ = cv2.connectedComponentsWithStats(mask, 8)
    return sum(1 <= int(s[4]) <= 64 for s in stats[1:]), int(np.count_nonzero(mask))


def detect_other_clusters(roi: np.ndarray, me: int) -> tuple[list[int], list[tuple[float, float, int]]]:
    """detect_other_clusters 는 마름모 안의 점 묶음을 찾아 상대 부대 방향 목록과 묶음 정보를 돌려줍니다.
    점 개수는 JPEG 에서 믿을 수 없어, 가까운 점을 팽창으로 묶은 군집의 위치·크기로 부대를 판단한다.
    반환: (정렬된 상대 방향 목록, [(cx, cy, 점 수)]). 이상이면 clusters 끝에 (-1.0, -1.0, -1) 표식을 붙이며, analyze 가 이것으로 이상을 판정한다.
    흰 사각형이 정확히 하나가 아니면 바로 ([], [표식]) 이다. find_white_boxes 를 다시 부르므로 analyze 경로에서는 두 번 계산된다.
    """
    boxes = find_white_boxes(roi)
    if len(boxes) != 1:
        return [], [(-1.0, -1.0, -1)]
    (x, y, w, h), _ = boxes[0]
    dots = cv2.bitwise_and(dot_mask(roi), diamond_mask(roi))
    # 흰 테두리 밖으로 번진 회색 JPEG 픽셀을 제거하고 인접한 유색 점은 남긴다.
    # 테두리 두께 5px 띠 안에서 무채색(채도 <= 7)이거나 밝은 저채도(최소 >= 70, 채도 < 35) 픽셀만 지운다.
    border = np.zeros_like(dots)
    cv2.rectangle(border, (x, y), (x + w - 1, y + h - 1), 255, 5)
    low, high = roi.min(axis=2), roi.max(axis=2)
    chroma = high.astype(np.int16) - low
    dots[(border > 0) & ((chroma <= 7) | ((low >= 70) & (chroma < 35)))] = 0
    # 고정 슬롯이 아니라 실제 검출한 흰 박스 내부를 제외한다.
    dots[y:y + h, x:x + w] = 0

    # JPEG에서 점이 합쳐지거나 갈라지므로 정확한 점 개수 대신
    # 8~12개 점군의 공간적 분포와 전체 밝은 픽셀 수로 부대를 찾는다.
    # 9x9 타원 팽창으로 한 부대의 흩어진 점을 한 연결 성분으로 잇고, 픽셀은 팽창 전 점만 센다.
    expanded = cv2.dilate(dots, cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (9, 9)))
    n, labels, _, _ = cv2.connectedComponentsWithStats(expanded, 8)
    others, clusters = [], []
    invalid = False
    for i in range(1, n):
        ys, xs = np.nonzero((labels == i) & (dots > 0))
        # 점 픽셀 12개 미만이거나 너무 좁은 묶음은 부대가 아닌 잡음으로 본다.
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
        # 기준 슬롯에서 가로 23·세로 17px 넘게 벗어나거나, 너무 넓거나(40x30 초과), me·이미 센 방향과 겹치면 이상이다.
        if (abs(cx - sx) > 23 or abs(cy - sy) > 17 or np.ptp(xs) > 40
                or np.ptp(ys) > 30 or direction == me or direction in others):
            invalid = True
        others.append(direction)
    # 상대는 많아야 두 부대이므로 묶음이 3개를 넘으면 배치를 믿을 수 없다(정확히 두 부대인지는 analyze 의 ALLOWED 검사가 본다).
    if len(clusters) > 3 or invalid:
        clusters.append((-1.0, -1.0, -1))
    return sorted(others), clusters


def analyze(img: np.ndarray) -> tuple[Detection, np.ndarray]:
    """analyze 는 1280x720 BGR 프레임에서 진입 패턴(me·others)을 판독해 Detection 과 잘라 낸 ROI 를 돌려줍니다.
    전투 진입 직후 내 부대와 상대 부대의 시작 방향을 정해야 이후 대상 선점·추적이 가능하므로 그 첫 판독을 맡는다.
    해상도가 다르면 고정 좌표가 의미 없으므로 바로 이상으로 돌려준다(이때 ROI 는 205x110 검은 배열로, 실제 ROI 폭 219 와 다르다).
    pi_app/frame_analysis.classify_battle_frame 이 'pattern' 모드에서 부른다.
    """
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
    """observe_camera 는 ROI 에서 흰 시점 사각형의 중앙과 방향별 개별 색 점 위치를 읽습니다(사각형 안쪽 점 포함).
    전투 중 대상 추적·공격 판정은 부대 묶음이 아니라 개별 점과 사각형 중앙이 필요해 analyze 와 따로 둔다.
    반환: (center 또는 None, {방향(None 포함): [(x, y), ...]}), 좌표는 ROI 기준 float.
    dim_directions 에 준 방향에서 색 점을 하나도 못 찾으면 밝기만으로 다시 찾는다(어두운 부대용).
    """
    boxes = find_white_boxes(roi)
    center = None
    if len(boxes) == 1:
        (x, y, w, h), sides = boxes[0]
        # 네 변이 다 보이거나 크기가 정상 사각형(약 64x45)과 같으면 경계 중앙을 그대로 쓴다.
        if len(sides) == 4 or (62 <= w <= 66 and 43 <= h <= 47):
            center = (x + (w - 1) / 2, y + (h - 1) / 2)
        elif 43 <= h <= 47 and w < 64 and sides == {'top','bottom','left'} and x+w == roi.shape[1]:
            center = (x+31.5, y+(h-1)/2)
        elif 43 <= h <= 47 and w < 64 and sides == {'top','bottom','right'} and x == 0:
            center = (x+w-1-31.5, y+(h-1)/2)
        # ROI 아래 경계에 닿아 아래 변만 잘린 경우는 정상 높이로 중앙 y 를 추정한다.
        elif sides == {'top', 'left', 'right'} and y + h == roi.shape[0] and h <= VIEWPORT_HEIGHT:
            center = (x + (w - 1) / 2, y + (VIEWPORT_HEIGHT - 1) / 2)
    low, high = roi.min(axis=2), roi.max(axis=2)
    chroma = high.astype(np.int16) - low
    # 축소와 JPEG 색차 서브샘플링 때문에 옅은 청록 부대 점이 거의 흰색이 된다.
    # 그래서 어두운 점은 채도 >= 24, 밝은 점(>= 100)은 채도 >= 8 만 있어도 색 점으로 본다.
    colored = ((high >= 35) & (chroma >= 24)) | ((high >= 100) & (chroma >= 8))
    interior = np.uint8(diamond_mask(roi) > 0)
    mask = np.uint8(colored) & interior
    # 채도 조건이 흰 사각형 선을 지우면서도 그 옆 색 점은 지우지 않는다.
    _, _, stats, centroids = cv2.connectedComponentsWithStats(mask, connectivity=8)
    groups = {}
    for stat, (px, py) in zip(stats[1:], centroids[1:]):
        # 1px 은 잡음, 64px 초과는 점 하나가 아니라 겹친 덩어리나 다른 그림으로 본다.
        if not 2 <= stat[cv2.CC_STAT_AREA] <= 64:
            continue
        direction = direction_at(px, py)
        groups.setdefault(direction, []).append((float(px), float(py)))
    missing = set(dim_directions) - groups.keys()
    if missing and len(boxes) == 1:
        # 어두운 부대는 채도 조건을 못 넘어도 검은 지도에 대해서는 밝기 대비가 충분하다.
        # 사각형 선이 점으로 잡히지 않도록 두께 3px 로 지운 뒤 찾는다.
        dim = dot_mask(roi) & interior
        (x, y, w, h), _ = boxes[0]
        cv2.rectangle(dim, (x, y), (x + w - 1, y + h - 1), 0, 3)
        _, _, stats, centroids = cv2.connectedComponentsWithStats(dim, connectivity=8)
        for stat, (px, py) in zip(stats[1:], centroids[1:]):
            direction = direction_at(px, py)
            area = stat[cv2.CC_STAT_AREA]
            # 축소 때문에 한 부대 전체가 하나의 작은 덩어리(64~256px, 32x24 이내)로 합쳐질 수 있다.
            compact_group = (64 < area <= 256 and stat[cv2.CC_STAT_WIDTH] <= 32
                             and stat[cv2.CC_STAT_HEIGHT] <= 24)
            if direction in missing and (2 <= area <= 64 or compact_group):
                groups.setdefault(direction, []).append((float(px), float(py)))
    return center, groups


def debug_image(roi: np.ndarray, det: Detection, output_path: Path) -> None:
    """debug_image 는 ROI 위에 마름모·흰 사각형·슬롯·점 묶음 중심을 그려 4배 확대 PNG 로 저장합니다.
    판독이 틀렸을 때 어느 단계(사각형·슬롯·묶음)에서 어긋났는지 눈으로 확인하려고 둔다.
    색: me 슬롯 초록, other 슬롯 주황, 나머지 회색, 묶음 중심 노랑(BGR). 최근접 확대라 픽셀이 그대로 보인다.
    """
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
    # cv2.imwrite 는 Windows 한글 경로를 못 다루므로 인코딩한 바이트를 numpy 로 직접 쓴다.
    encoded.tofile(str(output_path))


def main() -> int:
    """main 은 이미지 한 장을 읽어 패턴을 분류하고 결과·소요 시간을 출력한 뒤 종료 코드를 돌려줍니다.
    결과는 stdout, 시간·원인은 stderr 로 나눠 다른 스크립트가 결과 줄만 파싱할 수 있게 한다.
    종료 코드: 정상 패턴 0, 이상패턴(읽기 실패 포함) 1.
    """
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
