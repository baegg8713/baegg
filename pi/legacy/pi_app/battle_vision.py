"""전투 화면의 체력바를 읽고, 그 화면 위치를 미니맵 좌표의 대상 부대와 잇는 좌표 계산 모음입니다.

계층: 해석·판단(OpenCV 판독) + 순수 계산(좌표 변환). frame_analysis.classify_battle_frame 이 observe_battle_scene 을,
battle_camera.BattleCamera 가 project_target·visible_enemy_group·attack_cursor 등을 부른다.
조준점 계산은 algorithms.lead_cursor(가능하면 native C++ 구현)에 맡긴다.
좌표계 세 가지:
- 프레임: 노트북이 보내는 1280×720 JPEG 픽셀(FRAME_SIZE)
- 데스크톱: 실제 노트북 화면 1920×1080 픽셀(DESKTOP_SIZE, HID 절대좌표가 쓰는 기준)
- 미니맵: detect_gersang_minimap 의 미니맵 ROI 픽셀(흰 사각형 = 현재 시야)
"""
from math import dist
from typing import NamedTuple
from .algorithms import lead_cursor


# FRAME_SIZE 는 판독 기준 프레임 크기 (가로, 세로) 픽셀입니다.
# 모든 ROI 상수가 이 크기에서 맞춰졌으므로 다른 크기의 프레임은 frame_analysis 가 판독하지 않습니다.
FRAME_SIZE = (1280, 720)
# FRAME_CENTER 는 프레임 중앙(내 캐릭터가 보이는 시야 중심) 좌표입니다.
# 미니맵 흰 사각형 중심이 이 화면점에 대응한다고 보고 미니맵↔화면 변환의 원점으로 씁니다.
FRAME_CENTER = (640, 360)
# DESKTOP_SIZE 는 노트북 실제 화면 크기(픽셀)입니다.
# HID 마우스 절대좌표와 시퀀스 검증이 이 크기를 기준으로 하므로, 프레임 좌표는 1.5배 해 넘깁니다.
DESKTOP_SIZE = (1920, 1080)
# PLAYFIELD 는 프레임에서 전투 장면이 그려지는 영역 (left, top, right, bottom) 입니다(오른쪽·아래 배타).
# 좌우 160px 과 아래 y≥610(미니맵·UI 패널이 있는 띠)을 빼서, 그 위의 빨간색을 체력바로 오인하거나 그 위를 클릭하지 않게 합니다.
PLAYFIELD = (160, 0, 1120, 610)
# VIEWPORT_SCALE 은 미니맵 1px 이 화면에서 몇 px 인지(x, y) 입니다(흰 사각형 안에서 잰 비율).
# 미니맵 점만으로 화면 밖 대상의 화면 위치를 예측하고, 반대로 체력바 화면 위치를 미니맵 점과 비교하는 데 씁니다.
VIEWPORT_SCALE = (15.5, 16.0)  # 흰 사각형 안에서 잰, 미니맵 1px 당 화면 px.
# ASSOCIATION_RADIUS 는 체력바 발밑점을 미니맵으로 옮겼을 때 대상 부대 점과 같은 것으로 볼 최대 거리(미니맵 px)입니다.
# 8 미니맵 px 은 화면에서 약 125px 이라, 투영 오차와 부대의 퍼짐은 받아들이고 다른 부대는 거르는 정도로 고른 값으로 보입니다.
ASSOCIATION_RADIUS = 8.0


class HealthBar(NamedTuple):
    """HealthBar 는 화면에서 찾은 체력바 하나(테두리 사각형과 추정 발밑점, 프레임 좌표)입니다.

    체력바는 몬스터 머리 위에 그려지므로, 위치 비교·조준에는 사각형 대신 지면에 가까운 anchor 를 씁니다.
    rect 는 (x, y, 너비, 높이), anchor 는 (x, y).
    """
    rect: tuple[int, int, int, int]
    anchor: tuple[int, int]


class BattleScene(NamedTuple):
    """BattleScene 은 한 프레임의 전투 화면 판독 결과(체력바 목록과 중앙 가림 여부)입니다.

    중앙에 결과 배너 같은 것이 덮이면 그 아래 체력바를 믿을 수 없으므로 center_overlay 로 조준을 멈추게 합니다.
    """
    bars: tuple[HealthBar, ...]
    center_overlay: bool = False


class ScreenGroup(NamedTuple):
    """ScreenGroup 은 대상 부대로 묶인 화면 체력바들의 요약입니다.

    공격 조준(화면 좌표 center)과 진단 기록(미니맵 좌표 position, 평균 연관 오차)에 필요한 값을 한 번에 넘기려고 둡니다.
    center 는 발밑점 평균(프레임 px), position 은 그 점들을 미니맵으로 옮긴 평균, association_error 는 미니맵 px.
    """
    center: tuple[float, float]
    position: tuple[float, float]
    bars: tuple[HealthBar, ...]
    association_error: float


def project_target(camera, point):
    """project_target 은 미니맵 점을 현재 시야(흰 사각형 중심 camera) 기준의 프레임 좌표로 옮깁니다.

    대상이 아직 화면에 없을 때도 어느 쪽으로 화살표를 눌러야 할지 정하려면 화면 밖 위치까지 예측해야 합니다.
    결과는 프레임 범위를 벗어날 수 있다(음수·1280 초과).
    """
    return tuple(origin + (target - center) * scale for origin, target, center, scale
                 in zip(FRAME_CENTER, point, camera, VIEWPORT_SCALE))


def desktop_cursor(point):
    """desktop_cursor 는 프레임 좌표를 데스크톱(1920×1080) 정수 좌표로 늘립니다.

    HID 마우스가 데스크톱 픽셀로 움직이므로, 진단 로그에 실제로 보낼 좌표와 같은 단위로 남기기 위해서입니다.
    """
    return tuple(round(pixel * desktop / frame) for pixel, desktop, frame in zip(point, DESKTOP_SIZE, FRAME_SIZE))


def attack_cursor(own, target, lead_px):
    """attack_cursor 는 대상 부대 중심에서 내 부대 쪽으로 lead_px(데스크톱 px)만큼 당긴 조준점을 데스크톱 좌표로 돌려줍니다.

    프레임→데스크톱 배율을 여기서 한 번 정해, lead_px 가 사용자가 설정한 노트북 픽셀 그대로 적용되게 합니다(README 의 '앞쪽 거리').
    당김은 내 부대 중심이나 PLAYFIELD 경계에 먼저 닿으면 거기서 멈춘다.
    own·target 은 프레임 좌표, 계산은 algorithms.lead_cursor 가 한다.
    """
    scales = tuple(desktop / frame for desktop, frame in zip(DESKTOP_SIZE, FRAME_SIZE))
    return lead_cursor(own, target, lead_px, scales, PLAYFIELD)


def in_playfield(point):
    """in_playfield 는 프레임 좌표 point 가 PLAYFIELD 안(오른쪽·아래 배타)인지 돌려줍니다.

    UI 패널 위의 발밑점을 대상으로 삼으면 조준 클릭이 UI 를 눌러 버리므로 미리 거릅니다.
    """
    x, y = point
    left, top, right, bottom = PLAYFIELD
    return left <= x < right and top <= y < bottom


def mean_point(points):
    """mean_point 는 점들의 축별 산술 평균을 돌려줍니다.

    부대를 점 하나로 다룰 때(내 부대 중심, 후보군 안내점) 같은 계산을 여러 곳에서 쓰므로 둡니다.
    points 가 비어 있으면 빈 튜플이 나오므로 호출자가 비어 있지 않음을 보장한다.
    """
    return tuple(sum(axis) / len(axis) for axis in zip(*points))


def observe_battle_scene(frame):
    """observe_battle_scene 은 1280×720 BGR 프레임에서 체력바를 찾아 BattleScene 으로 돌려줍니다.

    몬스터 스프라이트는 모양이 제각각이라 직접 찾기 어렵고, 체력바(붉은 채움 + 아래 파란 띠)는 모양이 일정해 위치 단서로 씁니다.
    색 범위·크기·발밑 비율은 실제 캡처에서 맞춘 값이다(OpenCV HSV: H 0~179).
    """
    import cv2
    import numpy as np

    # 중앙 (548,328)-(732,393) 에 밝은 결과 배너가 덮이면 전투 화면을 더 조작할 수 없다고 보고 체력바를 읽지 않는다.
    # 밝음: 채널 최소 ≥170 이고 최대 ≥206 인 픽셀. 행의 64% 이상이 밝은 행이 32줄(영역 65줄의 약 절반) 이상이면 배너로 본다.
    banner = frame[328:393, 548:732]
    light = (banner.min(axis=2) >= 170) & (banner.max(axis=2) >= 206)
    if np.count_nonzero(light.mean(axis=1) >= .64) >= 32:
        return BattleScene((), True)

    left, top, right, bottom = PLAYFIELD
    roi = frame[top:bottom, left:right]
    hsv = cv2.cvtColor(roi, cv2.COLOR_BGR2HSV)
    # 체력바 채움색(빨강~주황). 빨강은 H 축 양 끝에 걸쳐 있어 0~19 와 173~179 두 범위를 합친다.
    warm = cv2.inRange(hsv, (0, 135, 130), (19, 255, 255))
    warm |= cv2.inRange(hsv, (173, 155, 130), (179, 255, 255))
    # 1×3 닫힘으로 JPEG 로 끊긴 가로 틈을 메우고, 1×13 열림으로 가로 13px 미만인 붉은 조각(스프라이트·이펙트)을 지운다.
    warm = cv2.morphologyEx(warm, cv2.MORPH_CLOSE, np.ones((1, 3), np.uint8))
    horizontal = np.ones((1, 13), np.uint8)
    warm = cv2.morphologyEx(warm, cv2.MORPH_OPEN, horizontal)
    _, _, stats, _ = cv2.connectedComponentsWithStats(warm, connectivity=8)
    # 체력바 바로 아래에 붙는 파란 띠. 붉은 조각이 진짜 체력바인지 확인하는 두 번째 단서다.
    blue = cv2.inRange(hsv, (94, 44, 118), (128, 215, 255))
    blue = cv2.morphologyEx(blue, cv2.MORPH_CLOSE, np.ones((1, 5), np.uint8))
    bars = []
    for x, y, w, h, area in stats[1:]:
        # ROI 가장자리에 닿은 조각은 잘린 바라 너비를 믿을 수 없어 버린다.
        # 크기: 너비 15~137, 높이 2~10, 외접 사각형의 65% 이상 채워진 가로 막대만 남긴다.
        if (x <= 1 or x + w >= roi.shape[1] - 1
                or not (15 <= w <= 137 and 2 <= h <= 10 and area >= w * h * .65)):
            continue
        # 붉은 바 아래 6줄, 왼쪽 5px 여유부터 최대 바 너비(138)까지에서 파란 띠를 찾는다.
        start = max(0, x - 5)
        stop = min(blue.shape[1], x + 138)
        stripe = blue[y + h:y + h + 6, start:stop]
        if not stripe.size:
            continue
        local_start = x - start
        # 붉은 바 바로 아래 구간과 가장 많이 겹치는 줄을 파란 띠로 고른다.
        overlap = np.count_nonzero(stripe[:, local_start:local_start + w], axis=1)
        row = stripe[int(np.argmax(overlap))]
        # 겹침이 11px 미만이거나 붉은 너비의 52% 미만이면 우연히 근처에 있던 파란색으로 본다.
        if overlap.max() < max(11, w * .52):
            continue
        # 체력이 줄면 붉은 채움은 짧아지지만 아래 띠는 전체 너비를 유지하는 경우가 많아, 띠로 원래 바 너비를 복원한다.
        # 옆 몬스터의 띠와 이어 붙지 않도록 왼쪽 끝이 붉은 바와 6px 이내인 구간만, 너비 상한을 두고 받는다.
        edges = np.flatnonzero(np.diff(np.r_[False, row > 0, False]))
        width_limit = min(139, w + 18) if w >= 80 else 139
        runs = [(a, b) for a, b in zip(edges[::2], edges[1::2])
                if abs(a - local_start) <= 6 and b - a <= width_limit]
        width = int(max(w, max((b - a for a, b in runs), default=0)))
        # 복원한 너비가 37px 미만이면 체력바 크기가 아니라고 보고 버린다.
        if width < 37:
            continue
        x, y, h = int(x) + left, int(y) + top, int(h)
        # 발밑점은 바 아래에 있다. 확보한 캡처에 바 크기가 두 종류라 아래 거리를 바 너비에 비례(×1.16)시켜 둘 다 맞춘다.
        foot = (x + width // 2, y + h + round(width * 1.16))
        if in_playfield(foot):
            bars.append(HealthBar((x, y, width, h), foot))
    return BattleScene(tuple(bars))


def visible_enemy_group(scene, camera, group_points, excluded):
    """visible_enemy_group 은 화면 체력바 중 현재 대상 부대에 속하는 것을 골라 발밑점 평균을 돌려줍니다.

    화면에는 내 부대·다른 상대 부대의 체력바도 함께 보이므로, 미니맵 점과의 거리로 어느 부대 것인지 가려야 엉뚱한 부대를 공격하지 않습니다.
    camera 는 흰 사각형 중심(미니맵 px), group_points 는 대상 부대 미니맵 점, excluded 는 내 부대·다른 부대 점.
    맞는 바가 없거나 화면이 가려졌으면 None.
    """
    if scene is None or scene.center_overlay or not group_points:
        return None
    matches = []
    for bar in scene.bars:
        if not in_playfield(bar.anchor):
            continue
        # project_target 의 역변환: 화면 발밑점을 미니맵 좌표로 옮긴다.
        point = tuple(position + (pixel - origin) / scale for position, pixel, origin, scale
                      in zip(camera, bar.anchor, FRAME_CENTER, VIEWPORT_SCALE))
        error = min(dist(point, dot) for dot in group_points)
        # 대상 점과 충분히 가깝고, 제외할 어떤 점보다도 1.2 미니맵 px 넘게 대상 쪽이 더 가까울 때만 대상 소속으로 본다.
        if error <= ASSOCIATION_RADIUS and all(dist(point, dot) > error + 1.2 for dot in excluded):
            matches.append((bar, point, error))
    if not matches:
        return None

    bars, points, errors = zip(*matches)
    return ScreenGroup(mean_point([bar.anchor for bar in bars]), mean_point(points), bars, sum(errors) / len(errors))
