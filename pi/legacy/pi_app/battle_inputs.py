"""전투 계획기(BattleCamera)가 쓰는 HID 입력 시퀀스를 저장·검증하고, 실행 직전 형태로 풀어 줍니다.

계층: 순수 계산 + 설정 저장(JSON 파일 I/O). decision.py 가 `~/.config/pi-packet/battle_inputs.json` 으로
BattleInputs 를 만들어 load 하고, battle_camera 가 resolve_start·at_aim·join_steps 로 시퀀스를 조립하며,
battle_input_editor(UI) 가 save·validate 를 부른다. 검증은 hid_sequence.validate_sequence 에 맡긴다.
좌표는 모두 노트북 데스크톱 픽셀(1920×1080, battle_vision.DESKTOP_SIZE) 기준이다.
"""
from copy import deepcopy
import json

from hid_sequence import RELEASE_GAP_MS, validate_sequence
from .battle_vision import DESKTOP_SIZE


# INWARD_POINTS 는 내 부대 방향(시계 3·6·9·12시)별로 전투 시작 때 우클릭할 데스크톱 좌표입니다.
# 내 캐릭터 화면 위치 (960,540) 에서 전장 안쪽으로 200px 떨어진 점이라, 시작 시퀀스의 'inward' 가 방향마다 달라야 합니다.
INWARD_POINTS = {3: (760, 540), 6: (960, 340), 9: (1160, 540), 12: (960, 740)}
# DEFAULT_START 는 전투 시작 시퀀스 기본값(Q → 6 → inward 로 이동 → 클릭 버튼 1)입니다.
# 'inward' 는 이름만 저장하고 실행 직전에 resolve_start 가 좌표로 바꿔, 한 설정으로 네 방향을 모두 처리합니다.
# hid_sequence.BUTTONS 에서 버튼 1 은 우클릭 비트(2)로 매핑된다. wait 단위는 ms.
DEFAULT_START = [{'keyboard': 'q'}, {'wait': 10}, {'keyboard': '6'}, {'wait': 10},
                 {'goto': 'inward'}, {'wait': 10}, {'click': 1}]
# DEFAULT_ATTACK 는 조준 지점으로 마우스를 옮긴 뒤 실행할 공격 기본값(뗌 간격 → E → 2000ms 대기)입니다.
# 첫 단계가 wait 이므로 at_aim 이 간격을 또 넣지 않고, 끝의 2초는 공격 동작이 끝나기 전에 다음 입력이 끼어들지 않게 하는 여유입니다.
DEFAULT_ATTACK = [{'wait': RELEASE_GAP_MS}, {'keyboard': 'e'}, {'wait': 2000}]
# DEFAULT_RETURN 은 다음 대상으로 넘어가기 전 시점을 본진으로 되돌리는 기본 입력(3 두 번, 사이 50ms)입니다.
# BATTLE_VISION.md 에 따르면 3 을 두 번 눌러도 시점이 돌아오지 않은 사례가 있어, 복귀 후에도 새 프레임으로 위치를 다시 확인한다.
DEFAULT_RETURN = [{'keyboard': '3'}, {'wait': 50}, {'keyboard': '3'}]
# DEFAULT_RETREAT 는 퇴각 3단계(Esc 로 메뉴 열기 → 화면 중앙 클릭 → Enter 로 확인) 기본 입력입니다.
# 단계마다 화면에서 메뉴·확인창을 확인한 뒤 다음 단계를 보내야 해서(battle_camera.next_retreat) 한 시퀀스로 합치지 않습니다.
DEFAULT_RETREAT = {'open': [{'keyboard': 'esc'}],
                   'click': [{'goto': {'x': 960, 'y': 540}}, {'wait': RELEASE_GAP_MS}, {'click': 2}],
                   'confirm': [{'keyboard': 'enter'}]}


def goto(point):
    """goto 는 (x, y) 를 HID 시퀀스의 절대좌표 이동 단계 dict 로 바꿉니다.

    hid_sequence 가 받는 {'goto': {'x', 'y'}} 형태를 한 곳에서 만들어 철자 실수를 막습니다.
    """
    return {'goto': {'x': point[0], 'y': point[1]}}


def resolve_start(steps, direction):
    """resolve_start 는 시작 시퀀스의 {'goto': 'inward'} 단계를 내 방향의 INWARD_POINTS 좌표로 바꿉니다.

    저장 형식은 방향과 무관하게 두고, 전투마다 다른 내 위치(3·6·9·12시)를 실행 직전에 반영하기 위해서입니다.
    """
    return [goto(INWARD_POINTS[direction]) if step == {'goto': 'inward'} else step for step in steps]


def at_aim(steps, point):
    """at_aim 은 조준 좌표로 이동하는 단계를 공격 시퀀스 앞에 붙입니다.

    이동과 키·클릭 사이에 간격(RELEASE_GAP_MS, 35ms)을 두어 게임이 옮긴 커서 위치를 반영한 뒤 입력을 받게 하려는 것으로 보이고,
    공격 시퀀스가 이미 wait 로 시작하면 간격을 겹쳐 넣지 않습니다.
    """
    gap = [] if steps and 'wait' in steps[0] else [{'wait': RELEASE_GAP_MS}]
    return [goto(point), *gap, *steps]


def join_steps(first, second):
    """join_steps 는 두 시퀀스를 이어 붙이고, 경계에 wait 가 없으면 RELEASE_GAP_MS 간격을 끼웁니다.

    앞 시퀀스의 마지막 뗌과 뒤 시퀀스의 첫 입력이 간격 없이 붙지 않게 하려는 것입니다(게임이 붙은 입력을 놓칠 수 있다고 보고 둔 간격으로 보인다).
    first 는 비어 있지 않다고 가정한다(first[-1] 접근).
    """
    gap = [{'wait': RELEASE_GAP_MS}] if second and 'wait' not in first[-1] and 'wait' not in second[0] else []
    return [*first, *gap, *second]


class BattleInputs:
    """BattleInputs 는 전투 입력 설정(시작·대상 3개·퇴각) 한 벌을 메모리와 JSON 파일로 들고 있는 객체입니다.

    UI 가 저장한 값이 BattleCamera 의 다음 입력부터 바로 쓰이도록 같은 객체를 공유하고,
    파일이 없거나 깨져도 기본값으로 전투가 돌아가게 기본 설정을 생성자에서 채웁니다.
    """

    def __init__(self, path=None):
        """__init__ 은 기본 설정으로 data 를 채우고 저장 경로를 기억합니다.

        path 가 None 이면 load·save 를 쓸 수 없고 기본값만 쓴다(테스트·BattleCamera 기본 인자용).
        targets 3개는 대상 순번별 lead_px(데스크톱 px)·pan_ms(화살표 1회 유지 ms)·attack·return 이다.
        """
        self.path = path
        self.data = {
            'start': deepcopy(DEFAULT_START),
            'targets': [{'lead_px': 200, 'pan_ms': 50, 'attack': deepcopy(DEFAULT_ATTACK),
                         'return': deepcopy(DEFAULT_RETURN)} for _ in range(3)],
            'retreat_gap_ms': 250,
            'retreat': deepcopy(DEFAULT_RETREAT),
        }

    def load(self):
        """load 는 파일이 있으면 읽어 검증한 뒤 data 를 통째로 바꿉니다.

        검증 전에 대입하지 않아, 잘못된 파일이면 예외만 나고 기본값이 그대로 남습니다.
        키 누락은 KeyError·TypeError 로 나오며 decision.py 가 잡아 기본값 사용 로그를 남긴다.
        """
        if self.path.exists():
            data = json.loads(self.path.read_text(encoding='utf-8'))
            self.validate(data)
            self.data = data

    def save(self, data):
        """save 는 data 를 검증하고 임시 파일에 쓴 뒤 replace 로 원자적으로 교체합니다.

        쓰는 도중 전원이 끊겨도 반쯤 쓴 JSON 이 남아 다음 기동의 load 가 실패하지 않게 하기 위해서입니다.
        파일 교체가 끝난 뒤에야 메모리 data 를 바꾼다.
        """
        self.validate(data)
        temporary = self.path.with_suffix('.tmp')
        temporary.write_text(json.dumps(data, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
        temporary.replace(self.path)
        self.data = data

    @staticmethod
    def validate(data):
        """validate 는 설정 전체를 실제 실행 형태로 조립해 hid_sequence 검증을 통과하는지 확인합니다.

        시퀀스 단독이 아니라 at_aim·join_steps 로 결합한 결과를 검증해야 실행 때 처음 실패하는 일이 없습니다.
        실패는 사용자에게 보일 한국어 메시지의 ValueError 로 알린다.
        """
        # 'inward' 를 좌표로 풀어야 goto 검증이 되므로 임의 방향(3시)으로 해석해 본다.
        validate_sequence(resolve_start(data['start'], 3), *DESKTOP_SIZE)
        targets = data['targets']
        if not isinstance(targets, list) or len(targets) != 3:
            raise ValueError('첫 번째부터 세 번째까지 대상 설정이 필요합니다.')
        for index, target in enumerate(targets, 1):
            # 상한: lead_px 2200 은 1920×1080 대각선(약 2203px)에 맞춘 값으로 보이고, pan_ms 3600000 은 1시간이다.
            # type(...) is not int 로 bool(True/False) 도 거른다.
            for key, label, minimum, maximum in (('lead_px', '조준 거리', 0, 2200),
                                                  ('pan_ms', '화살표 시간', 1, 3600000)):
                value = target[key]
                if type(value) is not int or not minimum <= value <= maximum:
                    raise ValueError(f'{index}번째 대상 {label}은 {minimum}~{maximum} 사이 정수여야 합니다.')
            # 화면 중앙을 임시 조준점으로 써서 이동 단계가 붙은 실제 모양을 검증한다.
            attack = at_aim(target['attack'], (960, 540))
            # 공격 시퀀스에 실제로 게임에 효과를 내는 입력이 하나도 없으면 공격이 영영 일어나지 않으므로 막는다.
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
