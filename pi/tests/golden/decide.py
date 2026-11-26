"""decide.py 는 Python 판단 계층(알고리즘·화면 매핑·보정·전투 입력 설정·BattleCamera·Hunter)의 결과를 골든 데이터로 저장합니다.

C++ decide 계층이 Python 판과 같은 값·문구·시퀀스를 내는지 비교하려고 존재한다.
- geometry.json: nearest_index, lead_cursor, attack_cursor, project_target, desktop_cursor, in_playfield, mean_point,
  visible_enemy_group, plan_approach 를 무작위 입력 수천 개로 부른 결과.
- mapping.json: ScreenMapping.fit/project/click_target, CornerCalibration.apply, battle_inputs(resolve_start·at_aim·join_steps·validate).
- battle_camera.jsonl: BattleCamera 를 무작위 전투 시나리오로 돌린 연산 목록과 매 단계 뒤의 상태(한 줄에 시나리오 하나).
- hunter.jsonl: Hunter.tick 을 무작위 필드 상태로 돌린 연산 목록과 매 틱 뒤의 결과·제출 시퀀스(한 줄에 시나리오 하나).
실행: cd pi/legacy && PYTHONPATH=/tmp/shim python3 ../tests/golden/decide.py [seed]
"""
import json
import random
import sys
from concurrent.futures import Future
from copy import deepcopy
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
PI = HERE.parents[1]
sys.path.insert(0, str(PI / 'legacy'))

from pi_app import hunting  # noqa: E402
from pi_app.algorithms import lead_cursor, nearest_index  # noqa: E402
from pi_app.battle_camera import BattleCamera, plan_approach  # noqa: E402
from pi_app.battle_inputs import BattleInputs, at_aim, join_steps, resolve_start  # noqa: E402
from pi_app.battle_vision import (  # noqa: E402
    BattleScene, HealthBar, attack_cursor, desktop_cursor, in_playfield, mean_point, project_target,
    visible_enemy_group,
)
from pi_app.corner_calibration import CornerCalibration  # noqa: E402
from pi_app.frame_analysis import RETREAT_DIALOG, RETREAT_MENU, RETREAT_NO_OVERLAY  # noqa: E402
from pi_app.hunting import Hunter  # noqa: E402
from pi_app.mapping import ScreenMapping  # noqa: E402
from pi_app.state import CharacterState  # noqa: E402
from pi_app.world import Entity  # noqa: E402

OUT = PI / 'tests' / 'data' / 'decide'
RETREAT_NAME = {None: None, RETREAT_MENU: 'menu', RETREAT_DIALOG: 'dialog', RETREAT_NO_OVERLAY: 'none'}


def jsonable(value):
    """jsonable 은 튜플·집합·dict 를 JSON 으로 쓸 수 있는 모양으로 바꿉니다(dict 키는 문자열, 집합은 정렬 목록)."""
    if isinstance(value, dict):
        return {('null' if k is None else str(k)): jsonable(v) for k, v in value.items()}
    if isinstance(value, (list, tuple)):
        return [jsonable(v) for v in value]
    if isinstance(value, (set, frozenset)):
        return sorted(jsonable(v) for v in value)
    if hasattr(value, 'item'):
        return value.item()
    return value


def error_text(error):
    return f'{type(error).__name__}: {error}'


# ---------------------------------------------------------------- 순수 기하

def point(rng, lo, hi, integer=False):
    if integer:
        return [rng.randint(lo, hi), rng.randint(lo, hi)]
    # 입력은 소수 넷째 자리로 줄여 데이터 파일을 작게 둔다(기대값은 줄인 입력으로 계산하므로 비교에는 영향이 없다).
    return [round(rng.uniform(lo, hi), 4), round(rng.uniform(lo, hi), 4)]


def geometry_cases(rng):
    out = {'nearest': [], 'lead': [], 'attack': [], 'project': [], 'desktop': [], 'playfield': [],
           'mean': [], 'visible': [], 'approach': []}
    for _ in range(2000):
        integer = rng.random() < .6
        origin = point(rng, -20, 20, integer)
        candidates = [point(rng, -20, 20, integer) + [rng.randint(0, 5) if rng.random() < .5 else rng.randint(0, 65535)]
                      for _ in range(rng.randint(0, 8))]
        out['nearest'].append({'origin': origin, 'candidates': candidates,
                               'expected': nearest_index(tuple(origin), [tuple(c) for c in candidates])})
    for _ in range(2000):
        own = point(rng, -100, 1400)
        target = own[:] if rng.random() < .05 else point(rng, -100, 1400)
        if rng.random() < .3:
            target[0] = own[0]
        if rng.random() < .3:
            target[1] = own[1]
        lead = rng.choice([0, 50, 200, rng.uniform(0, 3000)])
        scales = [rng.choice([1.5, 1.0, rng.uniform(.3, 3)]), rng.choice([1.5, 1.0, rng.uniform(.3, 3)])]
        bounds = [rng.uniform(-50, 300), rng.uniform(-50, 200), rng.uniform(800, 1400), rng.uniform(400, 800)]
        out['lead'].append({'own': own, 'target': target, 'lead': lead, 'scales': scales, 'bounds': bounds,
                            'expected': list(lead_cursor(tuple(own), tuple(target), lead, tuple(scales), tuple(bounds)))})
    for _ in range(1000):
        own, target = point(rng, 100, 1200), point(rng, 100, 700)
        lead = rng.choice([0, 200, rng.randint(0, 2200)])
        out['attack'].append({'own': own, 'target': target, 'lead': lead,
                              'expected': list(attack_cursor(tuple(own), tuple(target), lead))})
    for _ in range(1000):
        camera, dot = point(rng, 0, 220), point(rng, 0, 220)
        out['project'].append({'camera': camera, 'point': dot, 'expected': list(project_target(camera, dot))})
        frame = point(rng, -10, 1300, rng.random() < .5)
        out['desktop'].append({'point': frame, 'expected': list(desktop_cursor(frame))})
        edge = rng.choice([[160, 0], [1120, 610], [159.999, 609.5], [1119.99, 0]])
        probe = edge if rng.random() < .3 else point(rng, 100, 1200)
        out['playfield'].append({'point': probe, 'expected': in_playfield(probe)})
        dots = [point(rng, -50, 300, rng.random() < .5) for _ in range(rng.randint(1, 7))]
        out['mean'].append({'points': dots, 'expected': list(mean_point(dots))})
    for _ in range(1500):
        camera = point(rng, 40, 180)
        group = [point(rng, 20, 200) for _ in range(rng.randint(0, 4))]
        excluded = [point(rng, 20, 200) for _ in range(rng.randint(0, 5))]
        bars = []
        for _ in range(rng.randint(0, 6)):
            if group and rng.random() < .6:
                base = project_target(camera, rng.choice(group))
                anchor = (int(base[0] + rng.uniform(-150, 150)), int(base[1] + rng.uniform(-150, 150)))
            else:
                anchor = (rng.randint(100, 1200), rng.randint(-20, 700))
            width = rng.choice([106, 60, 80])
            bars.append(HealthBar((anchor[0] - width // 2, anchor[1] - 129, width, 6), anchor))
        overlay = rng.random() < .05
        scene = None if rng.random() < .05 else BattleScene(tuple(bars), overlay)
        visual = visible_enemy_group(scene, camera, [tuple(p) for p in group], [tuple(p) for p in excluded])
        expected = None if visual is None else {
            'center': list(visual.center), 'position': list(visual.position),
            'bars': [list(bar.rect) + list(bar.anchor) for bar in visual.bars], 'error': visual.association_error}
        out['visible'].append({
            'camera': camera, 'group': group, 'excluded': excluded,
            'scene': None if scene is None else {'overlay': overlay,
                                                 'bars': [list(b.rect) + list(b.anchor) for b in bars]},
            'expected': expected})
    arrows = ('right', 'left', 'down', 'up')
    for _ in range(2000):
        projected = [rng.uniform(-400, 1700), rng.uniform(-300, 1000)]
        if rng.random() < .2:
            projected = [rng.choice([320, 960, 560, 720, 640]), rng.choice([210, 500, 280, 440, 360])]
        rates = {}
        for arrow in arrows:
            if rng.random() < .4:
                rates[arrow] = rng.choice([0.0, rng.uniform(.01, .3)])
        blocked = sorted(a for a in arrows if rng.random() < .25)
        hold = rng.choice([50, 1, 57, rng.randint(1, 500)])
        closer = rng.random() < .4
        move = plan_approach(tuple(projected), rates, set(blocked), hold, search_closer=closer)
        out['approach'].append({'projected': projected, 'rates': [[k, v] for k, v in rates.items()],
                                'blocked': blocked, 'hold': hold, 'closer': closer,
                                'expected': None if move is None else list(move)})
    return out


# ---------------------------------------------------------------- 매핑·보정·전투 입력 설정

def mapping_cases(rng):
    out = {'fit': [], 'corner': [], 'inputs': []}
    for _ in range(600):
        samples = []
        kind = rng.random()
        count = rng.randint(3, 6) if kind > .05 else rng.randint(0, 2)
        sx, sy = rng.uniform(-60, 60), rng.uniform(-40, 40)
        for _ in range(count):
            dx, dy = rng.randint(-20, 20), rng.randint(-20, 20)
            if kind < .15:
                dy = dx * 2  # 일직선
            samples.append([dx, dy, round(960 + sx * (dx - dy) + rng.uniform(-3, 3), 3),
                            round(540 + sy * (dx + dy) + rng.uniform(-3, 3), 3)])
        mapping = ScreenMapping(y_offset=rng.choice([-80.0, 0.0, 10.0, rng.uniform(-200, 200)]), samples=samples)
        case = {'samples': samples, 'y_offset': mapping.y_offset}
        try:
            mapping.fit()
            case['fit'] = {'x': list(mapping.x_coeff), 'y': list(mapping.y_coeff), 'max_error': mapping.max_error}
        except ValueError as error:
            case['fit'] = {'error': str(error)}
            if rng.random() < .5:
                out['fit'].append(case)
                continue
            mapping.x_coeff = (rng.uniform(-60, 60), rng.uniform(-60, 60), 0)
            mapping.y_coeff = (rng.uniform(-40, 40), rng.uniform(-40, 40), 0)
            case['coeff'] = {'x': list(mapping.x_coeff), 'y': list(mapping.y_coeff)}
        queries = []
        for _ in range(8):
            px, py = rng.randint(0, 400), rng.randint(0, 400)
            mx, my = px + rng.randint(-25, 25), py + rng.randint(-25, 25)
            query = {'p': [px, py], 'm': [mx, my]}
            for name, call in (('project', lambda: mapping.project(px, py, mx, my)),
                               ('free', lambda: mapping.project(px, py, mx, my, check_bounds=False)),
                               ('click', lambda: mapping.click_target(px, py, mx, my))):
                try:
                    query[name] = list(call())
                except ValueError as error:
                    query[name] = str(error)
            queries.append(query)
        case['queries'] = queries
        out['fit'].append(case)
    for _ in range(1500):
        records = []
        base = (rng.choice([-15, 15, -10]), rng.choice([-5, 5, -8]))
        for _ in range(rng.randint(2, 6)):
            dx, dy = base
            if rng.random() < .3:
                dx += rng.randint(-3, 3)
            if rng.random() < .3:
                dy += rng.randint(-3, 3)
            if rng.random() < .05:
                dx, dy = -dx, -dy
            if rng.random() < .03:
                dx, dy = 0, 0
            start = [rng.randint(0, 500), rng.randint(0, 500)]
            if rng.random() < .1:
                start = [rng.uniform(0, 500), rng.uniform(0, 500)]
            records.append({'start': start, 'end': [start[0] + dx, start[1] + dy],
                            'screen_start': [960, 540], 'screen_target': [240, 0]})
        corner = CornerCalibration()
        corner.records = deepcopy(records)
        mapping = ScreenMapping(y_offset=0)
        case = {'records': records}
        try:
            corner.apply(mapping)
            case['expected'] = {'samples': mapping.samples, 'x': list(mapping.x_coeff), 'y': list(mapping.y_coeff),
                                'max_error': mapping.max_error, 'method': mapping.method}
        except ValueError as error:
            case['expected'] = {'error': str(error)}
        out['corner'].append(case)
    out['inputs'] = battle_input_cases(rng)
    return out


def battle_input_cases(rng):
    cases = []
    steps_pool = [{'keyboard': 'e'}, {'wait': 35}, {'wait': 2000}, {'click': 1}, {'goto': {'x': 10, 'y': 20}},
                  {'keydown': 'up'}, {'keyup': 'up'}, {'goto': 'inward'}, {'mousedown': 2}, {'mouseup': 2}]
    for _ in range(300):
        first = [rng.choice(steps_pool) for _ in range(rng.randint(1, 4))]
        second = [rng.choice(steps_pool) for _ in range(rng.randint(0, 4))]
        direction = rng.choice([3, 6, 9, 12])
        aim = [rng.randint(0, 1919), rng.randint(0, 1079)]
        cases.append({'kind': 'compose', 'first': first, 'second': second, 'direction': direction, 'aim': aim,
                      'start': resolve_start(first, direction), 'at_aim': at_aim(second, aim),
                      'join': join_steps(first, second)})
    mutations = [
        lambda d: d['targets'][rng.randrange(3)].update(lead_px=rng.choice([-1, 2201, 1.5, True, '3', 0, 2200])),
        lambda d: d['targets'][rng.randrange(3)].update(pan_ms=rng.choice([0, 1, 3600001, 2.0, False, 3600000])),
        lambda d: d['targets'][rng.randrange(3)].update(attack=[{'wait': 100}]),
        lambda d: d['targets'][rng.randrange(3)].update(attack=[{'keyboard': 'e'}, {'keyboard': 'f'}]),
        lambda d: d['targets'][rng.randrange(3)].update(attack=[]),
        lambda d: d['targets'][rng.randrange(3)].update(attack=[{'click': 1}]),
        lambda d: d['targets'][rng.randrange(3)].update(**{'return': []}),
        lambda d: d['targets'][rng.randrange(3)].update(**{'return': [{'keyboard': 'zz'}]}),
        lambda d: d['targets'][rng.randrange(3)].pop(rng.choice(['lead_px', 'pan_ms', 'attack', 'return'])),
        lambda d: d.update(retreat_gap_ms=rng.choice([-1, 0, 3600000, 3600001, 1.0, None])),
        lambda d: d.update(targets=d['targets'][:rng.randint(0, 2)]),
        lambda d: d.update(targets={}),
        lambda d: d['retreat'].update(open=[]),
        lambda d: d['retreat'].update(click=[{'click': 2}]),
        lambda d: d['retreat'].pop(rng.choice(['open', 'click', 'confirm'])),
        lambda d: d.pop(rng.choice(['start', 'targets', 'retreat_gap_ms', 'retreat'])),
        lambda d: d.update(start=[{'goto': 'outward'}]),
        lambda d: d.update(start=[{'keyboard': 'q'}, {'keyboard': '6'}]),
        lambda d: None,
    ]
    for _ in range(400):
        data = BattleInputs().data
        for _ in range(rng.randint(1, 2)):
            try:
                rng.choice(mutations)(data)
            except (IndexError, KeyError, TypeError, AttributeError):
                pass  # 앞 변형으로 구조가 이미 깨졌으면 두 번째 변형은 건너뛴다
        try:
            BattleInputs.validate(data)
            expected = None
        except (ValueError, KeyError, TypeError) as error:
            expected = error_text(error)
        cases.append({'kind': 'validate', 'data': data, 'expected': expected})
    return cases


# ---------------------------------------------------------------- BattleCamera 시나리오

def camera_summary(plan):
    rates = plan.movement_rates()
    return jsonable({
        'index': plan.index, 'started': plan.started, 'finished': plan.finished,
        'direction': plan.direction, 'groups': plan.groups, 'own_center': plan.own_center, 'allies': plan.allies,
        'target': plan.target, 'approach': plan.approach, 'candidate_groups': plan.candidate_groups,
        'tracked_at': plan.tracked_at, 'after': plan.after, 'rates': rates,
        'pending_movement': plan.pending_movement, 'blocked': plan.blocked_arrows, 'hidden_since': plan.hidden_since,
        'home_center': plan.home_center, 'retreat_stage': plan.retreat_stage, 'retreat_attempts': plan.retreat_attempts,
        'retreat_sent_at': plan.retreat_sent_at, 'retreat_input_ok': plan.retreat_input_ok,
        'last_progress': plan.last_progress, 'attack_pending': plan.attack_pending,
        'attack_sequence': plan.attack_sequence, 'attack_started': plan.attack_started,
        'attack_retries': plan.attack_retries, 'attack_returning': plan.attack_returning,
        'timeout_reason': plan.timeout_reason, 'retreat_request_logged': plan.retreat_request_logged,
        'retreat_at_limit': plan.retreat_at_limit, 'search_index': plan.search_index,
        'center_seen': plan.center_seen, 'detail': plan.detail, 'last_aim': plan.last_aim,
        'last_feedback': plan.last_feedback, 'battle_deadline': plan.battle_deadline,
    })


def random_settings(rng):
    settings = BattleInputs()
    data = settings.data
    for target in data['targets']:
        target['lead_px'] = rng.choice([0, 200, 60, rng.randint(0, 400)])
        target['pan_ms'] = rng.choice([50, 57, rng.randint(1, 200)])
        if rng.random() < .3:
            target['attack'] = [{'keyboard': 'e'}, {'wait': rng.randint(100, 3000)}]
        if rng.random() < .2:
            target['return'] = []
    data['retreat_gap_ms'] = rng.choice([250, 0, 100, 500])
    if rng.random() < .2:
        data['retreat']['open'] = [{'goto': {'x': 100, 'y': 100}}, {'wait': 35}, {'click': 2}]
    return settings


def camera_scenario(rng):
    settings = random_settings(rng)
    now = round(rng.uniform(0, 200), 3)
    entered = None if rng.random() < .3 else round(now - rng.uniform(0, 4), 3)
    plan = BattleCamera('battle', now, settings, entered_at=entered)
    me = rng.choice([3, 6, 9, 12])
    others = [d for d in (3, 6, 9, 12) if d != me]
    rng.shuffle(others)
    enemies = others[:rng.choice([2, 2, 2, 1, 3, 0])]
    center = [rng.uniform(70, 150), rng.uniform(40, 80)]
    offsets = {3: (35, 0), 6: (0, 25), 9: (-35, 0), 12: (0, -25)}
    clusters = {}
    for slot in [me] + enemies:
        ox, oy = offsets[slot]
        cx, cy = center[0] + ox + rng.uniform(-8, 8), center[1] + oy + rng.uniform(-6, 6)
        clusters[slot] = [[cx + rng.uniform(-4, 4), cy + rng.uniform(-4, 4)] for _ in range(rng.randint(1, 3))]
    ops = [{'op': 'create', 'now': now, 'entered': entered, 'settings': settings.data}]
    next_id = 0
    pending = None  # (id, sequence)
    pattern_at = rng.choice([0, 0, 1, 3, None])
    step = 0
    retreat_view_state = None

    def jitter_point(p, amount):
        return [round(p[0] + rng.uniform(-amount, amount), 3), round(p[1] + rng.uniform(-amount, amount), 3)]

    def observation(stamp):
        if rng.random() < .1:
            return None
        cam = None if rng.random() < .1 else [round(center[0], 3), round(center[1], 3)]
        groups = []
        for slot, points in clusters.items():
            if rng.random() < .15:
                continue
            sector = slot if rng.random() < .8 else rng.choice([None, 3, 6, 9, 12])
            groups.append([sector, [jitter_point(p, .8) for p in points]])
        if rng.random() < .2:
            groups.append([None, [jitter_point(center, 40)]])
        # 판독 결과는 방향마다 한 묶음이다(dict). 같은 방향으로 뽑힌 점은 한 묶음으로 합친다.
        merged = {}
        for sector, points in groups:
            merged.setdefault(sector, []).extend(points)
        return {'stamp': stamp, 'center': cam, 'groups': [[k, v] for k, v in merged.items()]}

    def scene_for(obs):
        if rng.random() < .25 or obs is None or obs['center'] is None:
            return None if rng.random() < .5 else {'overlay': rng.random() < .1, 'bars': []}
        bars = []
        for slot, points in clusters.items():
            if slot == me and rng.random() < .5:
                continue
            for p in points:
                if rng.random() < .6:
                    base = project_target(obs['center'], p)
                    anchor = [int(base[0] + rng.uniform(-30, 30)), int(base[1] + rng.uniform(-30, 30))]
                    bars.append([anchor[0] - 53, anchor[1] - 129, 106, 6, anchor[0], anchor[1]])
        return {'overlay': rng.random() < .05, 'bars': bars}

    def as_obs(obs):
        if obs is None:
            return None
        return (obs['stamp'], None if obs['center'] is None else tuple(obs['center']),
                {sector: [tuple(p) for p in points] for sector, points in obs['groups']})

    def as_scene(scene):
        if scene is None:
            return None
        return BattleScene(tuple(HealthBar(tuple(b[:4]), (b[4], b[5])) for b in scene['bars']), scene['overlay'])

    for step in range(rng.randint(25, 55)):
        now = round(now + rng.choice([.02, .05, .1, .1, .15, .3, .5, 1.0, 2.5]), 3)
        # 조건 바꾸기: 화면이 움직이거나 부대가 움직인다
        if rng.random() < .2:
            center = jitter_point(center, 6)
        if rng.random() < .15:
            slot = rng.choice(list(clusters))
            clusters[slot] = [jitter_point(p, 3) for p in clusters[slot]]
        if pattern_at is not None and step == pattern_at and plan.groups is None:
            stamp = round(now - rng.uniform(0, .2), 3)
            obs = observation(stamp)
            allies = [] if rng.random() < .1 else clusters[me]
            ops.append({'op': 'set_pattern', 'direction': me, 'groups': enemies, 'allies': allies, 'obs': obs})
            plan.set_pattern(me, tuple(enemies), tuple(tuple(p) for p in allies), as_obs(obs))
            ops[-1]['state'] = camera_summary(plan)
            continue
        # 사이 프레임 관측
        if rng.random() < .3:
            obs = observation(round(now - rng.uniform(0, .3), 3))
            ops.append({'op': 'observe', 'obs': obs})
            plan.observe(as_obs(obs))
            ops[-1]['state'] = camera_summary(plan)
        # 진행 중 입력 완료
        if pending is not None and rng.random() < .7:
            ident, sequence = pending
            finished_at = round(now - rng.uniform(0, .1), 3) if rng.random() < .7 else None
            ok = rng.random() < .8
            completed = len(sequence) if ok else rng.randint(0, len(sequence))
            reports = []
            if not ok and rng.random() < .4:
                reports.append({'step': completed, 'accepted': rng.random() < .7, 'pressed': rng.random() < .7})
            ops.append({'op': 'finish', 'id': ident, 'finished_at': finished_at, 'ok': ok,
                        'steps_completed': completed, 'reports': reports})
            if finished_at is not None:
                plan.input_finished_at = finished_at
            plan.future.set_result(SimpleNamespace(ok=ok, steps_completed=completed, reports=reports))
            pending = None
            # 화살표가 끝나면 시야가 움직인다(가끔 막힘)
            if ok and sequence and 'keydown' in sequence[0] and rng.random() < .75:
                arrow = sequence[0]['keydown']
                amount = rng.uniform(1, 8)
                axis = {'right': (0, 1), 'left': (0, -1), 'down': (1, 1), 'up': (1, -1)}.get(arrow)
                if axis:
                    center[axis[0]] += axis[1] * amount
        # 엔진 update_battle_camera 와 같은 순서의 판단 한 주기
        if rng.random() < .5 or retreat_view_state is None:
            retreat_view_state = None if rng.random() < .4 else {
                'stamp': round(now - rng.uniform(0, .8), 3),
                'view': rng.choice(['menu', 'dialog', 'none'])}
        obs = observation(round(now - rng.choice([0, .02, .05, .1, .25, .7]), 3))
        scene = scene_for(obs)
        mouse = rng.random() < .92
        keys = rng.random() < .95
        op = {'op': 'tick', 'now': now, 'obs': obs, 'scene': scene, 'retreat_view': retreat_view_state,
              'mouse': mouse, 'keys': keys}
        view = None
        if retreat_view_state is not None:
            view = (retreat_view_state['stamp'], {'menu': RETREAT_MENU, 'dialog': RETREAT_DIALOG,
                                                  'none': RETREAT_NO_OVERLAY}[retreat_view_state['view']])
        result = {}
        try:
            if plan.retreat_stage == 'failed' and plan.finished and not plan.retry_retreat_at_limit(now):
                result['skipped'] = True
            else:
                trigger = plan.retreat_trigger(now)
                result['trigger'] = trigger
                if trigger and not plan.retreat_request_logged:
                    plan.timeout_reason = trigger
                    plan.retreat_request_logged = True
                if plan.future is not None and not plan.future.done():
                    result['busy'] = True
                else:
                    sequence = plan.next_sequence(as_obs(obs), now, mouse_ready=mouse, keys_ready=keys,
                                                  retreat_view=view, scene=as_scene(scene))
                    result['sequence'] = sequence
                    if sequence:
                        next_id += 1
                        plan.future = Future()
                        pending = (next_id, sequence)
                        result['submitted'] = next_id
        except Exception as error:  # noqa: BLE001 - Python 이 예외를 내는 경로도 C++ 가 예외를 내는지 본다
            result['error'] = error_text(error)
        op['result'] = jsonable(result)
        op['state'] = camera_summary(plan)
        ops.append(op)
        if 'error' in result:
            break
    return ops


# ---------------------------------------------------------------- Hunter 시나리오

class FakeHid:
    def __init__(self):
        self.calls = []
        self.cancelled = 0
        self.future = None

    def cancel_sequence(self):
        self.cancelled += 1

    def submit_sequence(self, sequence, *, jitter=True):
        self.calls.append({'steps': deepcopy(sequence), 'jitter': jitter})
        self.future = Future()
        return self.future


def entity_json(ident, entity, world):
    engaged = world.engagements.get(ident)
    return {'id': ident, 'x': entity.x, 'y': entity.y, 'seen': entity.seen, 'moved_at': entity.moved_at,
            'type_code': entity.type_code, 'subtype': entity.subtype,
            'engagement': None if engaged is None else {'actor': engaged.get('actor'), 'stamp': engaged['stamp'],
                                                         'hold_s': engaged['hold_s']},
            'wait_signal_at': world.wait_signals.get(ident), 'paired_signal_at': world.paired_wait_signals.get(ident)}


def state_json(state, epoch, now):
    w = state.world
    return {'capture_epoch': epoch, 'capturing': state.capturing, 'connection_closed': state.connection_closed,
            'session': w.session, 'player': w.player, 'phase': state.phase(now).name,
            'combat': state.combat, 'combat_epoch': state.combat_epoch, 'field_confirmed': state.field_confirmed,
            'dead': state.dead, 'checking_whisper': state.checking_whisper, 'satiety': w.satiety,
            'ended_until': state.ended_until, 'battle': w.battle, 'waiting_since': w.waiting_since,
            'battle_number': state.battle_number,
            'battle_target': None if state.battle_target is None else [state.battle_target[0],
                                                                       state.battle_target[1][0],
                                                                       state.battle_target[1][1]],
            'entities': [entity_json(i, e, w) for i, e in w.entities.items()]}


def hunter_summary(hunter):
    return jsonable({
        'enabled': hunter.enabled, 'reason': hunter.reason, 'next_click': hunter.next_click,
        'next_candidate_log': hunter.next_candidate_log, 'target_id': hunter.target_id,
        'target_type': hunter.target_type, 'last_clicked_type': hunter.last_clicked_type,
        'last_confirmed_battle': hunter.last_confirmed_battle, 'field_idle_since': hunter.field_idle_since,
        'observed_battle': hunter.observed_battle, 'min_satiety': hunter.min_satiety,
        'field_action': hunter.field_action, 'mode_next': hunter.mode_next,
        'mode_setup_after': hunter.mode_setup_after, 'prepared_epoch': hunter.prepared_epoch,
        'satiety_chance': hunter.satiety_chance, 'has_future': hunter.future is not None,
    })


def hunter_scenario(rng):
    hid = FakeHid()
    hunter = Hunter()
    epoch = 1
    state = CharacterState()
    w = state.world
    state.capturing = True
    state.field_confirmed = True
    state.combat = rng.choice([True, True, None, False])
    state.combat_epoch = 1 if state.combat else 0
    w.session = 1
    w.player = 1
    w.satiety = rng.choice([2500, 2500, 1500, 700, None])
    own = Entity(100, 100, 1000)
    w.entities[1] = own
    pool = [0x8000 | rng.randint(1, 0x7FFF) for _ in range(6)] + [rng.randint(2, 100) for _ in range(2)]
    mapping = ScreenMapping(y_offset=rng.choice([-80.0, 10.0, 0.0]),
                            x_coeff=(rng.choice([10, 45, 30]), rng.choice([0, -45, -10]), 0),
                            y_coeff=(rng.choice([5, 24.5, 15]), rng.choice([5, 24.5, 0]), 0))
    if rng.random() < .1:
        mapping = ScreenMapping()
    mono = rng.uniform(0, 50)
    now = 1000.0
    hunter.enabled = rng.random() < .9
    hunter.min_satiety = rng.choice([0, 0, 0, 1, 1000])
    ops = [{'op': 'create', 'mapping': {'y_offset': mapping.y_offset,
                                        'x': None if mapping.x_coeff is None else list(mapping.x_coeff),
                                        'y': None if mapping.y_coeff is None else list(mapping.y_coeff)},
            'enabled': hunter.enabled, 'min_satiety': hunter.min_satiety}]
    draws = []

    def fake_uniform(a, b):
        value = a + (b - a) * rng.random()
        draws.append(['uniform', a, b, value])
        return value

    def fake_random():
        value = rng.random()
        draws.append(['random', value])
        return value

    next_id = 0
    current = None
    with patch.object(hunting.random, 'uniform', fake_uniform), patch.object(hunting.random, 'random', fake_random):
        for _ in range(rng.randint(30, 70)):
            dt = rng.choice([.05, .1, .3, .7, 1.0, 1.5, 3.0])
            if rng.random() < .03:
                dt = 300
            mono = round(mono + dt, 3)
            now = round(now + dt, 3)
            # 세계 바꾸기
            for ident in pool:
                roll = rng.random()
                if roll < .15:
                    w.entities.pop(ident, None)
                elif roll < .6:
                    entity = w.entities.get(ident)
                    if entity is None:
                        entity = w.entities[ident] = Entity(type_code=rng.choice([0x44, 0x44, 0x44, 0x44, 0x48, 0x42, 0x43, None, 0x99]),
                                                            subtype=rng.choice([None, 3, 5, 5]))
                    x = (own.x if own.x is not None else 100) + rng.randint(-30, 30)
                    y = own.y + rng.randint(-30, 30)
                    if entity.x is not None and (entity.x, entity.y) != (x, y) and rng.random() < .8:
                        entity.moved_at = round(now - rng.choice([0, 0, 0, .1, .3, .6, 2]), 3)
                    entity.x, entity.y, entity.seen = x, y, round(now - rng.uniform(0, 1), 3)
                if ident in w.entities and rng.random() < .05:
                    w.engagements[ident] = {'actor': rng.choice([None, 1, 77]), 'stamp': now, 'hold_s': 11}
                if rng.random() < .03:
                    w.engagements.pop(ident, None)
                if rng.random() < .04:
                    w.wait_signals[ident] = round(now - rng.uniform(0, 3), 3)
                if rng.random() < .03:
                    w.paired_wait_signals[ident] = round(now - rng.uniform(0, 12), 3)
            if rng.random() < .3 and own.x is not None:
                own.x += rng.randint(-2, 2)
                own.seen = now
            if own.x is None:
                own.x = 100
            elif rng.random() < .03:
                own.x = None
            if rng.random() < .08:
                w.satiety = rng.choice([None, 0, 300, 499, 500, 999, 1000, 2000, 2001, 2500])
            if state.combat is not True and rng.random() < .25:
                state.combat = True
                state.combat_epoch += 1
            elif state.combat is True and rng.random() < .03:
                state.combat = rng.choice([None, False])
            if w.battle and rng.random() < .4 or not w.battle and rng.random() < .05:
                w.battle = not w.battle
                if w.battle:
                    state.battle_number += 1
                    if rng.random() < .5:
                        ident = rng.choice(pool)
                        state.battle_target = (ident, (rng.choice([0x44, 0x48]), rng.choice([3, 5, 110])))
                else:
                    state.ended_until = mono + rng.choice([0, 1])
            if w.waiting_since is not None and rng.random() < .5 or w.waiting_since is None and rng.random() < .03:
                w.waiting_since = None if w.waiting_since is not None else now
            # 사람이 바꾸는 표시·연결 상태는 잠깐씩만 켠다(오래 켜 두면 사냥 경로를 거의 못 지난다).
            state.dead = rng.random() < .03
            state.checking_whisper = rng.random() < .03
            state.connection_closed = rng.random() < .02
            state.field_confirmed = rng.random() < .97
            if rng.random() < .02:
                w.player = rng.choice([1, 1, 2])
            if rng.random() < .02:
                # 새 캡처(상태 객체 교체)
                fresh = CharacterState()
                fresh.world, fresh.capturing, fresh.field_confirmed = w, True, True
                fresh.combat, fresh.combat_epoch = state.combat, state.combat_epoch
                fresh.battle_number = state.battle_number
                state = fresh
                epoch += 1
            # 명령
            if rng.random() < .04:
                ops.append({'op': 'stop'})
                before = hid.cancelled
                hunter.stop(hid)
                ops[-1]['cancels'] = hid.cancelled - before
            if rng.random() < (.05 if hunter.enabled else .25):
                hunter.enabled = True
                hunter.min_satiety = rng.choice([0, 0, 1, 1000])
                ops.append({'op': 'enable', 'min_satiety': hunter.min_satiety})
            # HID 결과
            if current is not None and rng.random() < .7:
                status = rng.choice(['completed'] * 6 + ['failed', 'cancelled', 'cancelled', 'cursor_unconfirmed', 'busy'])
                reports = []
                if rng.random() < .5:
                    for step_index in range(rng.randint(1, 3)):
                        reports.append({'accepted': rng.random() < .8,
                                        'channel': rng.choice(['absolute mouse', 'keyboard']),
                                        'cpu': 3, 'end_ms': 1.5 + step_index, 'pressed': rng.random() < .5,
                                        'start_ms': 1.0 + step_index, 'step': step_index})
                timings = [{'ms': 12, 'step': 0}] if rng.random() < .5 else []
                error = None if status == 'completed' else rng.choice(['stopped', 'actual (50,60)', 'disconnected'])
                result = SimpleNamespace(ok=status == 'completed', status=status, error=error, reports=reports,
                                         step_timings=timings)
                ops.append({'op': 'result', 'id': current, 'status': status, 'error': error, 'reports': reports,
                            'step_timings': timings})
                hid.future.set_result(result)
                current = None
            ready = {'absolute_mouse': rng.random() < .93, 'keyboard': rng.random() < .95}
            before_calls, before_cancels = len(hid.calls), hid.cancelled
            draws.clear()
            snapshot = state_json(state, epoch, now)
            op = {'op': 'tick', 'mono': mono, 'now': now, 'status': ready, 'state': snapshot}
            try:
                op['message'] = hunter.tick(state, mapping, hid, ready, now, mono)
            except Exception as error:  # noqa: BLE001
                op['error'] = error_text(error)
            calls = hid.calls[before_calls:]
            if calls:
                next_id += 1
                current = next_id
            op['submitted'] = calls
            op['cancels'] = hid.cancelled - before_cancels
            op['draws'] = list(draws)
            op['hunter'] = hunter_summary(hunter)
            ops.append(op)
    return ops


def main():
    seed = int(sys.argv[1]) if len(sys.argv) > 1 else 20261126
    rng = random.Random(seed)
    OUT.mkdir(parents=True, exist_ok=True)
    (OUT / 'geometry.json').write_text(json.dumps(geometry_cases(rng), ensure_ascii=False))
    (OUT / 'mapping.json').write_text(json.dumps(jsonable(mapping_cases(rng)), ensure_ascii=False))
    with (OUT / 'battle_camera.jsonl').open('w', encoding='utf-8') as out:
        for _ in range(25):
            out.write(json.dumps(camera_scenario(rng), ensure_ascii=False) + '\n')
    with (OUT / 'hunter.jsonl').open('w', encoding='utf-8') as out:
        for _ in range(25):
            out.write(json.dumps(hunter_scenario(rng), ensure_ascii=False) + '\n')
    for path in sorted(OUT.iterdir()):
        print(path.name, path.stat().st_size)


if __name__ == '__main__':
    main()
