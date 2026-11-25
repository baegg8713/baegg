"""Persist and resolve the input sequences used by the battle planner."""
from copy import deepcopy
import json

from hid_sequence import RELEASE_GAP_MS, validate_sequence
from .battle_vision import DESKTOP_SIZE


INWARD_POINTS = {3: (760, 540), 6: (960, 340), 9: (1160, 540), 12: (960, 740)}
DEFAULT_START = [{'keyboard': 'q'}, {'wait': 10}, {'keyboard': '6'}, {'wait': 10},
                 {'goto': 'inward'}, {'wait': 10}, {'click': 1}]
DEFAULT_ATTACK = [{'wait': RELEASE_GAP_MS}, {'keyboard': 'e'}, {'wait': 2000}]
DEFAULT_RETURN = [{'keyboard': '3'}, {'wait': 50}, {'keyboard': '3'}]
DEFAULT_RETREAT = {'open': [{'keyboard': 'esc'}],
                   'click': [{'goto': {'x': 960, 'y': 540}}, {'wait': RELEASE_GAP_MS}, {'click': 2}],
                   'confirm': [{'keyboard': 'enter'}]}


def goto(point):
    return {'goto': {'x': point[0], 'y': point[1]}}


def resolve_start(steps, direction):
    return [goto(INWARD_POINTS[direction]) if step == {'goto': 'inward'} else step for step in steps]


def at_aim(steps, point):
    gap = [] if steps and 'wait' in steps[0] else [{'wait': RELEASE_GAP_MS}]
    return [goto(point), *gap, *steps]


def join_steps(first, second):
    gap = [{'wait': RELEASE_GAP_MS}] if second and 'wait' not in first[-1] and 'wait' not in second[0] else []
    return [*first, *gap, *second]


class BattleInputs:
    def __init__(self, path=None):
        self.path = path
        self.data = {
            'start': deepcopy(DEFAULT_START),
            'targets': [{'lead_px': 200, 'pan_ms': 50, 'attack': deepcopy(DEFAULT_ATTACK),
                         'return': deepcopy(DEFAULT_RETURN)} for _ in range(3)],
            'retreat_gap_ms': 250,
            'retreat': deepcopy(DEFAULT_RETREAT),
        }

    def load(self):
        if self.path.exists():
            data = json.loads(self.path.read_text(encoding='utf-8'))
            self.validate(data)
            self.data = data

    def save(self, data):
        self.validate(data)
        temporary = self.path.with_suffix('.tmp')
        temporary.write_text(json.dumps(data, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
        temporary.replace(self.path)
        self.data = data

    @staticmethod
    def validate(data):
        validate_sequence(resolve_start(data['start'], 3), *DESKTOP_SIZE)
        targets = data['targets']
        if not isinstance(targets, list) or len(targets) != 3:
            raise ValueError('첫 번째부터 세 번째까지 대상 설정이 필요합니다.')
        for index, target in enumerate(targets, 1):
            for key, label, minimum, maximum in (('lead_px', '조준 거리', 0, 2200),
                                                  ('pan_ms', '화살표 시간', 1, 3600000)):
                value = target[key]
                if type(value) is not int or not minimum <= value <= maximum:
                    raise ValueError(f'{index}번째 대상 {label}은 {minimum}~{maximum} 사이 정수여야 합니다.')
            attack = at_aim(target['attack'], (960, 540))
            if not any(set(step) & {'keyboard', 'keydown', 'click', 'mousedown', 'keyboard_string'}
                       for step in target['attack'] if isinstance(step, dict)):
                raise ValueError(f'{index}번째 대상의 공격 입력을 추가하세요.')
            validate_sequence(attack, *DESKTOP_SIZE)
            validate_sequence(join_steps(attack, target['return']), *DESKTOP_SIZE)
        gap = data['retreat_gap_ms']
        if type(gap) is not int or not 0 <= gap <= 3600000:
            raise ValueError('퇴각 확인 간격은 0~3600000ms 사이 정수여야 합니다.')
        for stage in DEFAULT_RETREAT:
            validate_sequence(data['retreat'][stage], *DESKTOP_SIZE)
