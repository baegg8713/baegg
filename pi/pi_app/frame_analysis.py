"""Pure JPEG and minimap analysis functions."""
from .battle_vision import FRAME_SIZE, observe_battle_scene

RETREAT_MENU = '퇴각 시스템 메뉴 확인'
RETREAT_DIALOG = '퇴각 확인창 확인'
RETREAT_NO_OVERLAY = '퇴각 메뉴·확인창 미검출'

def classify_battle_frame(jpg, mode='pattern'):
    import cv2
    import numpy as np
    from detect_gersang_minimap import (
        ALLOWED, CAMERA_X2, CROP_X1, CROP_Y1, CROP_Y2, SLOT_ORDER, analyze, direction_at, observe_camera,
    )

    frame = cv2.imdecode(np.frombuffer(jpg, dtype=np.uint8), cv2.IMREAD_COLOR)
    width, height = FRAME_SIZE
    if frame is None or frame.shape != (height, width, 3):
        return None, '입력 이미지 해상도가 1280x720이 아님', None, None, None
    if mode in ('camera', 'retreat'):
        dim_directions = SLOT_ORDER if mode == 'camera' else ()
        camera = observe_camera(frame[CROP_Y1:CROP_Y2, CROP_X1:CAMERA_X2], dim_directions=dim_directions)
        if mode == 'retreat':
            return None, detect_retreat_overlay(frame), None, camera, None
        scene = observe_battle_scene(frame)
        detail = '미니맵 추적 중' if camera[0] else '흰 사각형 미검출'
        return None, detail, None, camera, scene
    detection, roi = analyze(frame)
    if detection.valid:
        camera = observe_camera(roi, dim_directions=(detection.me, *detection.others))
        number = sorted(ALLOWED).index((detection.me, tuple(detection.others))) + 1
        others = '·'.join(str(direction) for direction in detection.others)
        pattern = f'{number}번 · 내 위치 {detection.me}시 / 상대 {others}시'
        _, groups = camera
        for x, y, _ in detection.clusters:
            direction = direction_at(x, y)
            if direction in detection.others:
                groups.setdefault(direction, [(x, y)])
        allies = tuple(groups.get(detection.me, ()))
        if not allies:
            return None, '전투 패턴 확인 · 내 부대 점 검출 대기', detection.me, camera, None
        return (pattern, detection.me, tuple(detection.others), allies), '미니맵 판독 완료', detection.me, camera, None
    camera = observe_camera(roi)
    if detection.me is not None:
        return None, f'예외 패턴 · {detection.reason}', detection.me, camera, None
    return None, detection.reason, None, camera, None


def detect_retreat_overlay(frame):
    """Identify centered game dialogs by their borders in the 1280×720 stream."""
    import cv2
    import numpy as np

    left, top = 530, 232
    gray = cv2.cvtColor(frame[top:425, left:750], cv2.COLOR_BGR2GRAY).astype(np.int16)

    def horizontal(y, x1, x2):
        # Cover nearby pixel rows to allow for capture and JPEG rounding.
        band = gray[y - top - 2:y - top + 4, x1 - left:x2 - left]
        return np.median(np.abs(np.diff(band, axis=0)), axis=1).max()

    def vertical(x, y1, y2):
        band = gray[y1 - top:y2 - top, x - left - 2:x - left + 4]
        return np.median(np.abs(np.diff(band, axis=1)), axis=0).max()

    # A confirmation dialog can be drawn on top of the still-open system menu.
    if (min(horizontal(300, 553, 724), horizontal(419, 553, 724),
            vertical(535, 309, 408), vertical(744, 309, 408)) >= 50
            and min(horizontal(y, x, x + 42) for y in (389, 405) for x in (614, 684)) >= 50):
        return RETREAT_DIALOG
    if (min(horizontal(y, 590, 689) for y in (236, 258)) >= 60
            and min(horizontal(y, 602, 676) for y in (274, 300, 326, 351)) >= 65
            and min(vertical(x, 264, 348) for x in (573, 708)) >= 45):
        return RETREAT_MENU
    return RETREAT_NO_OVERLAY
