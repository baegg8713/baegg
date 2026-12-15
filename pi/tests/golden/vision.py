"""vision.py 는 Python 화면 판독(classify_battle_frame·analyze·observe_camera·observe_battle_scene·detect_retreat_overlay)의
결과를 골든 데이터로 저장합니다.

C++ interpret/vision 이 Python 판과 같은 좌표·문구를 내는지 비교하려고 존재한다(좌표는 정확히, 실수는 1e-6).
JPEG 바이트 자체를 저장해 C++ 가 같은 바이트를 디코드하게 한다(인코더 차이 배제).
이미지 묶음:
  (a) pi/battle_vision_images/*.png 를 1280x720 로 늘린 것과, 그 안의 미니맵 확대 그림을 219x110 으로 줄여 ROI 에 붙인 것
      (JPEG 품질 여러 개)
  (b) legacy/tests/test_battle_vision.py 의 합성 방식을 변형한 무작위 프레임(점 묶음·흰 사각형·체력바·배너·잡음)
  (c) 퇴각 시스템 메뉴/확인창 합성
  (d) 해상도가 다르거나 JPEG 가 아닌 입력
출력: pi/tests/data/vision/frames.bin(JPEG 를 이어 붙인 것), cases.json(이름·위치·기대값).
실행: cd pi/legacy && PYTHONPATH=/tmp/shim python3 ../tests/golden/vision.py [seed] [count]
"""
import json
import random
import sys
from pathlib import Path

import cv2
import numpy as np

HERE = Path(__file__).resolve().parent
PI = HERE.parents[1]
sys.path.insert(0, str(PI / 'legacy'))

import detect_gersang_minimap as minimap  # noqa: E402
from pi_app.battle_vision import observe_battle_scene  # noqa: E402
from pi_app.frame_analysis import (  # noqa: E402
    RETREAT_DIALOG, RETREAT_MENU, RETREAT_NO_OVERLAY, classify_battle_frame, detect_retreat_overlay,
)

OUT = PI / 'tests' / 'data' / 'vision'
RETREAT = {RETREAT_DIALOG: 'dialog', RETREAT_MENU: 'menu', RETREAT_NO_OVERLAY: 'none'}
ROI = (slice(minimap.CROP_Y1, minimap.CROP_Y2), slice(minimap.CROP_X1, minimap.CAMERA_X2))


def camera_json(camera):
    if camera is None:
        return None
    center, groups = camera
    return {'center': None if center is None else [float(center[0]), float(center[1])],
            'groups': {('0' if k is None else str(k)): [[float(x), float(y)] for x, y in v]
                       for k, v in groups.items()}}


def scene_json(scene):
    if scene is None:
        return None
    return {'overlay': bool(scene.center_overlay),
            'bars': [[int(v) for v in bar.rect] + [int(bar.anchor[0]), int(bar.anchor[1])] for bar in scene.bars]}


def classify_json(jpeg, mode):
    pattern, detail, direction, camera, scene = classify_battle_frame(jpeg, mode)
    out = {'detail': detail, 'direction': direction, 'camera': camera_json(camera), 'scene': scene_json(scene)}
    if pattern is not None:
        text, me, others, allies = pattern
        out['pattern'] = {'text': text, 'me': me, 'others': list(others),
                          'allies': [[float(x), float(y)] for x, y in allies]}
    else:
        out['pattern'] = None
    return out


def mask_digest(mask):
    ys, xs = np.nonzero(mask)
    return [int(len(xs)), int(np.sum(ys.astype(np.int64) * mask.shape[1] + xs))]


def apply_current_opening_policy(result):
    """Adapt the legacy two-opponent oracle using its measured clusters and camera points."""
    opening = result['analyze']
    reason = opening['reason']
    if not reason:
        return
    reading = result['classify']['pattern']
    if reason == '아군 포함 4부대 감지 · 3부대 필요':
        me, others = opening['me'], opening['others']
        opening.update(valid=True, reason='', output=f"me: {me}, other: {','.join(map(str, others))}")
        camera = result['camera_dim']
        groups = camera['groups'].copy()
        for x, y, _ in opening['clusters']:
            direction = minimap.direction_at(x, y)
            if direction in others:
                groups.setdefault(str(direction), [[x, y]])
        reading['camera'] = dict(camera, groups=groups)
        allies = groups.get(str(me))
        if allies:
            number = 13 + (3, 6, 9, 12).index(me)
            text = f"{number}번 · 내 위치 {me}시 / 상대 {'·'.join(map(str, others))}시"
            reading.update(detail='미니맵 판독 완료', pattern=dict(text=text, me=me, others=others, allies=allies))
        else:
            reading['detail'] = '전투 패턴 확인 · 내 부대 점 검출 대기'
    else:
        updated = reason.replace('3부대 필요', '상대 2~3부대 필요').replace('중복되어 3부대 배치를', '중복되어 배치를')
        opening['reason'] = updated
        reading['detail'] = reading['detail'].replace(reason, updated)


def expected(jpeg):
    """jpeg 한 장의 기대값 묶음을 만든다. 해상도가 맞지 않으면 classify 결과만 둔다."""
    result = {'classify': {mode: classify_json(jpeg, mode) for mode in ('pattern', 'camera', 'retreat')}}
    frame = cv2.imdecode(np.frombuffer(jpeg, np.uint8), cv2.IMREAD_COLOR)
    if frame is None or frame.shape != (720, 1280, 3):
        return result
    detection, roi = minimap.analyze(frame)
    result['analyze'] = {
        'me': detection.me, 'others': list(detection.others), 'reason': detection.reason,
        'valid': detection.valid, 'output': detection.output(),
        'clusters': [[float(x), float(y), int(n)] for x, y, n in detection.clusters],
        'box_sides': {str(d): sorted(s) for d, s in detection.box_sides.items()},
        'white_lines': [list(map(int, line)) for line in detection.white_lines],
    }
    result['boxes'] = [[int(x), int(y), int(w), int(h), sorted(s)] for (x, y, w, h), s in minimap.find_white_boxes(roi)]
    result['diamond'] = mask_digest(minimap.diamond_mask(roi))
    result['camera_plain'] = camera_json(minimap.observe_camera(roi))
    result['camera_dim'] = camera_json(minimap.observe_camera(roi, dim_directions=minimap.SLOT_ORDER))
    result['scene'] = scene_json(observe_battle_scene(frame))
    result['retreat'] = RETREAT[detect_retreat_overlay(frame)]
    apply_current_opening_policy(result)
    return result


def encode(frame, quality, optimize=True):
    # 허프만 표 최적화로 검은 바탕 프레임을 1/3 로 줄인다(디코드 결과는 같고, 데이터 크기를 수 MB 로 유지하려고).
    ok, data = cv2.imencode('.jpg', frame, [cv2.IMWRITE_JPEG_QUALITY, quality, cv2.IMWRITE_JPEG_OPTIMIZE, int(optimize)])
    assert ok
    return data.tobytes()


# ---- (a) 실제 캡처 그림 -------------------------------------------------------------

# PANELS 는 설명 그림 안 미니맵 확대 그림의 위치(x1, y1, x2, y2)입니다(눈으로 맞춘 값, 정확할 필요는 없다).
PANELS = {
    'roi.png': [(548, 103, 977, 320)],
    'target_and_aim.png': [(22, 120, 482, 348), (515, 120, 975, 348)],
    'arrow_10ms_zero.png': [(22, 120, 482, 348), (515, 120, 975, 348)],
    'return_no_motion.png': [(22, 120, 482, 348), (515, 120, 975, 348)],
}


def real_cases(rng):
    cases = []
    for path in sorted((PI / 'battle_vision_images').glob('*.png')):
        image = cv2.imread(str(path))
        whole = cv2.resize(image, (1280, 720), interpolation=cv2.INTER_AREA)
        for quality in (60,):
            cases.append((f'real/{path.stem}/whole_q{quality}', encode(whole, quality)))
        for index, (x1, y1, x2, y2) in enumerate(PANELS.get(path.name, [])):
            panel = cv2.resize(image[y1:y2, x1:x2], (219, 110), interpolation=cv2.INTER_AREA)
            for variant in ((0, 1, 2) if index == 0 else (0, 2)):
                frame = np.zeros((720, 1280, 3), np.uint8)
                if variant:
                    frame[:] = whole
                frame[ROI] = panel
                if variant == 2:
                    # 밝기를 조금 바꿔 임계값 근처를 지나게 한다.
                    frame[ROI] = np.clip(panel.astype(np.int16) + rng.randint(-12, 12), 0, 255).astype(np.uint8)
                for quality in ((65,) if variant == 1 else (70, 90)):
                    cases.append((f'real/{path.stem}/panel{index}_v{variant}_q{quality}', encode(frame, quality)))
    return cases


# ---- (b) 합성 전투 프레임 ------------------------------------------------------------

DOT_COLORS = [(230, 240, 250), (200, 190, 90), (90, 200, 230), (60, 60, 200), (200, 120, 60),
              (110, 70, 30), (30, 70, 115), (31, 26, 22), (30, 27, 25), (160, 200, 120), (240, 240, 240)]


def draw_group(rng, roi, cx, cy):
    color = rng.choice(DOT_COLORS)
    if rng.random() < .25:
        # 한 덩어리로 합쳐진 부대(테스트의 compact 그룹).
        w, h = rng.randint(4, 14), rng.randint(3, 10)
        cv2.rectangle(roi, (cx - w // 2, cy - h // 2), (cx + w // 2, cy + h // 2), color, -1)
        return
    rows, cols = rng.randint(2, 4), rng.randint(2, 5)
    step = rng.choice((3, 4, 5))
    size = rng.choice((1, 2, 2))
    for r in range(rows):
        for c in range(cols):
            if rng.random() < .12:
                continue
            x = cx + (c - cols // 2) * step + rng.randint(-1, 1)
            y = cy + (r - rows // 2) * step + rng.randint(-1, 1)
            jitter = tuple(int(np.clip(v + rng.randint(-20, 20), 0, 255)) for v in color)
            cv2.rectangle(roi, (x, y), (x + size - 1, y + size - 1), jitter, -1)


def draw_minimap(rng, roi):
    if rng.random() < .6:
        roi[:] = np.clip(rng.randint(40, 90) + np.random.randint(-25, 25, roi.shape), 0, 255).astype(np.uint8)
        diamond = minimap.DIAMOND + np.array([rng.randint(-3, 3), rng.randint(-3, 3)])
        cv2.fillConvexPoly(roi, diamond, (rng.randint(0, 6),) * 3)
    me = rng.choice(minimap.SLOT_ORDER)
    boxes = rng.choices((0, 1, 2), (1, 10, 1))[0]
    for index in range(boxes):
        sx, sy = minimap.SLOTS[me] if index == 0 and rng.random() < .8 else (rng.randint(20, 210), rng.randint(15, 105))
        w, h = rng.choice((64, 64, 64, 60, 66, 52, 75)), rng.choice((45, 45, 45, 43, 40, 34, 55))
        x, y = sx - w // 2 + rng.randint(-6, 6), sy - h // 2 + rng.randint(-6, 6)
        if rng.random() < .15:
            y = 110 - h + rng.randint(5, 20)  # 아래가 잘린 사각형
        if rng.random() < .1:
            x = 219 - w + rng.randint(3, 12)  # 오른쪽이 잘린 사각형
        color = (rng.randint(160, 255),) * 3
        thick = rng.choice((1, 1, 2))
        sides = [((x, y), (x + w - 1, y)), ((x, y + h - 1), (x + w - 1, y + h - 1)),
                 ((x, y), (x, y + h - 1)), ((x + w - 1, y), (x + w - 1, y + h - 1))]
        if rng.random() < .2:
            sides.pop(rng.randrange(4))
        for a, b in sides:
            cv2.line(roi, a, b, color, thick)
        if rng.random() < .15:
            cv2.line(roi, (x, y + h), (x, y + h + rng.randint(2, 6)), color, 1)  # 아래로 붙은 점
        # 사각형 안의 아군 점.
        if rng.random() < .85:
            draw_group(rng, roi, x + w // 2 + rng.randint(-8, 8), y + h // 2 + rng.randint(-6, 6))
    others = [d for d in minimap.SLOT_ORDER if d != me]
    count = rng.choices((0, 1, 2, 3), (1, 2, 8, 2))[0]
    for d in rng.sample(others, count):
        sx, sy = minimap.SLOTS[d]
        draw_group(rng, roi, sx + rng.randint(-14, 14), sy + rng.randint(-10, 10))
    for _ in range(rng.choices((0, 1, 2), (6, 2, 1))[0]):
        draw_group(rng, roi, rng.randint(40, 190), rng.randint(20, 100))
    if rng.random() < .3:
        for _ in range(rng.randint(1, 30)):
            x, y = rng.randint(0, 218), rng.randint(0, 109)
            roi[y, x] = [rng.randint(0, 255) for _ in range(3)]


def smooth_background(rng, height, width):
    """JPEG 가 작게 압축되도록 낮은 주파수 무늬에 작은 잡음 조각만 더한 배경을 만든다."""
    base = np.random.randint(0, rng.randint(40, 140), (rng.randint(4, 16), rng.randint(6, 28), 3)).astype(np.uint8)
    image = cv2.resize(base, (width, height), interpolation=cv2.INTER_CUBIC)
    for _ in range(rng.randint(0, 4)):
        h, w = rng.randint(10, 60), rng.randint(10, 90)
        y, x = rng.randint(0, height - h), rng.randint(0, width - w)
        image[y:y + h, x:x + w] = np.random.randint(0, 255, (h, w, 3)).astype(np.uint8)
    return image


def draw_bar(rng, frame, x, y):
    w = rng.randint(20, 140)
    h = rng.randint(2, 7)
    red = rng.choice(((43, 90, 220), (30, 60, 230), (60, 110, 240), (40, 40, 200), (20, 120, 250)))
    blue = rng.choice(((210, 171, 140), (230, 190, 120), (200, 150, 110), (180, 160, 150)))
    fill = w if rng.random() < .6 else rng.randint(10, w)
    frame[y:y + h, x:x + fill] = red
    if rng.random() < .85:
        gap = rng.choice((0, 1, 1, 2))
        stripe_w = w + rng.choice((0, 0, rng.randint(-10, 30)))
        frame[y + h + gap:y + h + gap + rng.randint(2, 5), x + rng.randint(-3, 3):x + max(1, stripe_w)] = blue


def draw_playfield(rng, frame):
    if rng.random() < .25:
        frame[0:610, 160:1120] = smooth_background(rng, 610, 960)
        frame[0, 0] = 1  # 배경 표시: 이 프레임은 품질을 낮춰 저장한다(synthetic_cases)
    for _ in range(rng.choices((0, 1, 2, 4, 6), (2, 3, 3, 2, 1))[0]):
        draw_bar(rng, frame, rng.randint(150, 1110), rng.randint(0, 600))
    for _ in range(rng.randint(0, 3)):
        # 아래 띠가 없는 붉은 효과.
        x, y = rng.randint(160, 1100), rng.randint(0, 600)
        frame[y:y + rng.randint(2, 12), x:x + rng.randint(5, 120)] = (43, 90, 220)
    if rng.random() < .12:
        frame[320:400, 520:760] = (187, 222, 239)
        frame[334:378, 615:671] = (18, 36, 56)
    elif rng.random() < .05:
        # 배너 문턱 근처: 절반 정도만 밝다.
        top = rng.randint(320, 360)
        frame[top:top + rng.randint(25, 40), 540:740] = (180, 215, 230)


def synthetic_cases(rng, count):
    cases = []
    for index in range(count):
        frame = np.zeros((720, 1280, 3), np.uint8)
        draw_minimap(rng, frame[ROI])
        if rng.random() < .6:
            draw_playfield(rng, frame)
        if rng.random() < .08:
            draw_retreat(rng, frame, rng.choice(('menu', 'dialog')))
        quality = rng.choice((55, 70, 80, 88, 92, 95, 98))
        if frame[0, 0, 0] == 1:
            quality = min(quality, 60)
        cases.append((f'synthetic/{index:04d}', encode(frame, quality)))
    return cases


# ---- (c) 퇴각 창 -------------------------------------------------------------------

def draw_retreat(rng, frame, kind):
    shift = rng.choice((0, 0, 0, 1, -1, 2))
    light = (rng.randint(150, 240),) * 3
    dark = (rng.randint(10, 60),) * 3
    if kind in ('menu', 'both'):
        frame[232:360, 570:712] = dark
        for y in (236, 258):
            cv2.line(frame, (585, y + shift), (695, y + shift), light, 1)
        for y in (274, 300, 326, 351):
            if rng.random() < .93:
                cv2.line(frame, (598, y + shift), (680, y + shift), light, 1)
        for x in (573, 708):
            cv2.line(frame, (x + shift, 262), (x + shift, 350), light, 1)
    if kind in ('dialog', 'both'):
        frame[296:424, 532:748] = dark
        for y in (300, 419):
            cv2.line(frame, (548, y + shift), (730, y + shift), light, 1)
        for x in (535, 744):
            if rng.random() < .95:
                cv2.line(frame, (x + shift, 305), (x + shift, 412), light, 1)
        for y in (389, 405):
            for x in (614, 684):
                cv2.line(frame, (x - 2, y + shift), (x + 46, y + shift), light, 1)


def retreat_cases(rng, count):
    cases = []
    for index in range(count):
        frame = np.zeros((720, 1280, 3), np.uint8)
        if rng.random() < .3:
            frame[:] = smooth_background(rng, 720, 1280) // 2
        draw_minimap(rng, frame[ROI])
        kind = rng.choice(('menu', 'dialog', 'both', 'none'))
        if kind != 'none':
            draw_retreat(rng, frame, kind)
        cases.append((f'retreat/{kind}_{index:03d}', encode(frame, rng.choice((60, 75, 85, 95)))))
    return cases


# ---- (d) 잘못된 입력 ---------------------------------------------------------------

def odd_cases():
    small = np.zeros((360, 640, 3), np.uint8)
    cv2.rectangle(small, (10, 10), (100, 100), (255, 255, 255), 2)
    gray = np.zeros((720, 1280), np.uint8)
    return [('odd/small', encode(small, 90)), ('odd/garbage', bytes(range(256)) * 4),
            ('odd/gray_1280', encode(gray, 90)), ('odd/png_frame', cv2.imencode('.png', np.zeros((720, 1280, 3), np.uint8))[1].tobytes())]


def legacy_test_cases():
    """legacy/tests/test_battle_vision.py 의 JPEG 프레임 두 개를 그대로 만든다."""
    frame = np.zeros((720, 1280, 3), dtype=np.uint8)
    roi = frame[ROI]
    cv2.rectangle(roi, (77, 15), (139, 59), (200, 200, 200), 1)
    cv2.rectangle(roi, (112, 31), (124, 39), (31, 26, 22), -1)
    cv2.rectangle(roi, (172, 58), (180, 64), (30, 70, 115), -1)
    cv2.rectangle(roi, (113, 83), (121, 89), (110, 70, 30), -1)
    opening = encode(frame, 95, optimize=False)
    frame = np.zeros((720, 1280, 3), dtype=np.uint8)
    frame[250:254, 605:662] = (43, 90, 220)
    frame[255:258, 605:662] = (210, 171, 140)
    frame[215:221, 425:469] = (43, 90, 220)
    frame[222:226, 425:531] = (210, 171, 140)
    frame[280:285, 700:800] = (43, 90, 220)
    bars = encode(frame, 88, optimize=False)
    return [('legacy/opening_compact_ally', opening), ('legacy/two_bar_sizes', bars)]


def main():
    seed = int(sys.argv[1]) if len(sys.argv) > 1 else 20261126
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 300
    rng = random.Random(seed)
    np.random.seed(seed)
    cases = legacy_test_cases() + real_cases(rng) + synthetic_cases(rng, count) + retreat_cases(rng, 60) + odd_cases()
    OUT.mkdir(parents=True, exist_ok=True)
    blob = bytearray()
    entries = []
    for name, jpeg in cases:
        entries.append({'name': name, 'offset': len(blob), 'length': len(jpeg), 'expected': expected(jpeg)})
        blob += jpeg
    (OUT / 'frames.bin').write_bytes(bytes(blob))
    (OUT / 'cases.json').write_text(json.dumps({'seed': seed, 'cases': entries}, ensure_ascii=False))
    valid = sum(1 for e in entries if e['expected']['classify']['pattern']['pattern'] is not None)
    exception = sum(1 for e in entries if e['expected']['classify']['pattern']['detail'].startswith('예외 패턴'))
    bars = sum(len((e['expected'].get('scene') or {}).get('bars', [])) for e in entries)
    retreat = {}
    for e in entries:
        retreat[e['expected'].get('retreat')] = retreat.get(e['expected'].get('retreat'), 0) + 1
    print(f'{len(entries)} cases, {len(blob) / 1e6:.2f} MB, valid patterns {valid}, exception {exception}, '
          f'bars {bars}, retreat {retreat}')


if __name__ == '__main__':
    main()
