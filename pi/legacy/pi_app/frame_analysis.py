"""노트북 화면 JPEG 한 장을 해석해 전투 배치·미니맵 시점·체력바·퇴각 창 상태를 돌려주는 순수 함수 모음입니다.

계층: 해석·판단(순수 계산, OpenCV). frame_input.FrameInterpretation 의 해석 스레드가 classify_battle_frame 을
프레임마다 부르고, 미니맵 판독은 최상위 detect_gersang_minimap, 체력바 판독은 battle_vision 을 부른다.
입력 영상은 1920×1080 데스크톱을 1280×720 으로 줄인 것이어야 하며, 좌표는 모두 그 1280×720 픽셀이다.
"""
from .battle_vision import FRAME_SIZE, observe_battle_scene

# RETREAT_MENU·RETREAT_DIALOG·RETREAT_NO_OVERLAY 는 퇴각 모드 판독 결과(시스템 메뉴·확인창·둘 다 없음)입니다.
# 사람이 읽는 상태 문구이면서 battle_camera.next_retreat 와 decision 이 값 비교로 단계를 정하는 키라, 문구를 바꾸면 두 곳이 함께 바뀝니다.
RETREAT_MENU = '퇴각 시스템 메뉴 확인'
RETREAT_DIALOG = '퇴각 확인창 확인'
RETREAT_NO_OVERLAY = '퇴각 메뉴·확인창 미검출'

def classify_battle_frame(jpg, mode='pattern'):
    """classify_battle_frame 은 JPEG 를 디코드해 mode 에 맞는 판독을 하고 5튜플을 돌려줍니다.

    한 프레임을 전투 단계(배치 읽기·전투 중 추적·퇴각)마다 다른 비용으로 보려고 mode 로 나눴습니다(전투 중엔 10 FPS 로 불림).
    반환: (pattern, detail, direction, camera, scene)
      - pattern: 'pattern' 모드에서 배치가 확정되면 (표시 문구, 내 방향, 상대 방향 튜플, 내 부대 점들), 아니면 None
      - detail: 상태 문구(퇴각 모드에서는 RETREAT_* 중 하나)
      - direction: 판독된 내 방향(3·6·9·12) 또는 None
      - camera: observe_camera 결과 (흰 사각형 중심 또는 None, {방향: [미니맵 점]}) — 미니맵 ROI 좌표
      - scene: 'camera' 모드에서만 battle_vision.BattleScene
    """
    # cv2·numpy 와 미니맵 모듈은 무거워서, 영상 판독을 쓰지 않는 실행 경로가 import 비용을 치르지 않게 함수 안에서 불러온다.
    import cv2
    import numpy as np
    from detect_gersang_minimap import (
        ALLOWED, CAMERA_X2, CROP_X1, CROP_Y1, CROP_Y2, SLOT_ORDER, analyze, direction_at, observe_camera,
    )

    frame = cv2.imdecode(np.frombuffer(jpg, dtype=np.uint8), cv2.IMREAD_COLOR)
    width, height = FRAME_SIZE
    # 모든 ROI 좌표가 1280×720 기준이라 다른 해상도는 잘못된 영역을 읽게 되므로 판독하지 않는다.
    if frame is None or frame.shape != (height, width, 3):
        return None, '입력 이미지 해상도가 1280x720이 아님', None, None, None
    if mode in ('camera', 'retreat'):
        # 전투 중에는 어두워진 부대 점도 찾도록 네 방향 모두를 dim 후보로 넘긴다. 퇴각 중에는 점이 필요 없다.
        dim_directions = SLOT_ORDER if mode == 'camera' else ()
        # CAMERA_X2(379) 는 패턴 영역 끝(CROP_X2=365)보다 넓다. 시점이 오른쪽 끝일 때 흰 사각형이 패턴 영역 밖으로 나가기 때문이다.
        camera = observe_camera(frame[CROP_Y1:CROP_Y2, CROP_X1:CAMERA_X2], dim_directions=dim_directions)
        if mode == 'retreat':
            return None, detect_retreat_overlay(frame), None, camera, None
        scene = observe_battle_scene(frame)
        detail = '미니맵 추적 중' if camera[0] else '흰 사각형 미검출'
        return None, detail, None, camera, scene
    detection, roi = analyze(frame)
    if detection.valid:
        camera = observe_camera(roi, dim_directions=(detection.me, *detection.others))
        # 배치 번호는 허용 배치 12개를 (내 방향, 상대 방향들) 오름차순으로 정렬한 1부터의 순번이다(README).
        number = sorted(ALLOWED).index((detection.me, tuple(detection.others))) + 1
        others = '·'.join(str(direction) for direction in detection.others)
        pattern = f'{number}번 · 내 위치 {detection.me}시 / 상대 {others}시'
        _, groups = camera
        # observe_camera 가 상대 방향의 점을 못 찾았으면 analyze 의 군집 중심을 대신 넣어 후보군이 비지 않게 한다.
        # setdefault 라 점이 이미 있는 방향은 건드리지 않는다(camera 튜플 안의 dict 를 직접 고친다).
        for x, y, _ in detection.clusters:
            direction = direction_at(x, y)
            if direction in detection.others:
                groups.setdefault(direction, [(x, y)])
        allies = tuple(groups.get(detection.me, ()))
        # 내 부대 점이 없으면 조준 기준(내 부대 중심)을 못 정하므로 배치를 확정하지 않고 다음 프레임을 기다린다.
        if not allies:
            return None, '전투 패턴 확인 · 내 부대 점 검출 대기', detection.me, camera, None
        return (pattern, detection.me, tuple(detection.others), allies), '미니맵 판독 완료', detection.me, camera, None
    camera = observe_camera(roi)
    # 내 위치는 읽혔지만 허용 배치가 아니면 '예외 패턴' 접두어를 붙인다. frame_input 이 이 접두어로 퇴각 판단을 확정한다.
    if detection.me is not None:
        return None, f'예외 패턴 · {detection.reason}', detection.me, camera, None
    return None, detection.reason, None, camera, None


def detect_retreat_overlay(frame):
    """detect_retreat_overlay 는 1280×720 화면 중앙에 뜬 게임 대화상자의 테두리로 퇴각 메뉴·확인창을 구분합니다.

    색·글자는 테마와 JPEG 손실에 흔들리므로, 위치가 고정된 테두리 선의 밝기 변화(경계 대비)만 봅니다.
    반환은 RETREAT_DIALOG·RETREAT_MENU·RETREAT_NO_OVERLAY 중 하나. 좌표·임계값은 실제 캡처에서 맞춘 값이다.
    """
    import cv2
    import numpy as np

    # 대화상자가 들어갈 수 있는 중앙 영역 (530,232)-(750,425) 만 회색조로 잘라 둔다. int16 은 diff 음수를 위해서다.
    left, top = 530, 232
    gray = cv2.cvtColor(frame[top:425, left:750], cv2.COLOR_BGR2GRAY).astype(np.int16)

    def horizontal(y, x1, x2):
        """horizontal 은 화면 y 줄 근처에서 x1~x2 구간 가로 테두리의 세로 방향 밝기 변화 크기를 돌려줍니다.

        한 줄만 보면 캡처 축소·JPEG 반올림으로 선이 한두 픽셀 밀릴 때 놓치므로, y-2~y+3 여섯 줄의 인접 차이 중 최대를 씁니다.
        값은 열마다 차이의 중앙값이라, 선이 구간 대부분에 이어져 있어야 크게 나온다.
        """
        band = gray[y - top - 2:y - top + 4, x1 - left:x2 - left]
        return np.median(np.abs(np.diff(band, axis=0)), axis=1).max()

    def vertical(x, y1, y2):
        """vertical 은 화면 x 열 근처에서 y1~y2 구간 세로 테두리의 가로 방향 밝기 변화 크기를 돌려줍니다.

        horizontal 과 같은 이유로 x-2~x+3 여섯 열을 보고, 행마다의 중앙값으로 짧은 잡음 대비를 무시합니다.
        """
        band = gray[y1 - top:y2 - top, x - left - 2:x - left + 4]
        return np.median(np.abs(np.diff(band, axis=1)), axis=0).max()

    # 확인창은 열린 시스템 메뉴 위에 겹쳐 그려질 수 있으므로 확인창을 먼저 검사한다.
    # 바깥 테두리 네 변(y=300·419, x=535·744)과 아래쪽 두 칸(x=614·684 에서 폭 42, y=389·405 의 가로선)이 모두 대비 50 이상이어야 한다.
    # 아래쪽 두 칸은 확인·취소 버튼으로 보인다.
    if (min(horizontal(300, 553, 724), horizontal(419, 553, 724),
            vertical(535, 309, 408), vertical(744, 309, 408)) >= 50
            and min(horizontal(y, x, x + 42) for y in (389, 405) for x in (614, 684)) >= 50):
        return RETREAT_DIALOG
    # 시스템 메뉴: y=236·258 의 가로선 두 개, y=274~351 의 가로선 네 개, x=573·708 의 세로 테두리.
    # 각각 제목 띠·메뉴 항목 구분선·좌우 테두리로 보인다. 임계값은 확인창보다 높다(60·65·45).
    if (min(horizontal(y, 590, 689) for y in (236, 258)) >= 60
            and min(horizontal(y, 602, 676) for y in (274, 300, 326, 351)) >= 65
            and min(vertical(x, 264, 348) for x in (573, 708)) >= 45):
        return RETREAT_MENU
    return RETREAT_NO_OVERLAY
