"""새 전투 프레임을 보고 시점(화살표) 이동, 마우스 조준 공격, 퇴각 단계를 차례로 계획하는 전투 상태 기계입니다.

계층: 해석·판단. decision.py 가 전투마다 BattleCamera 를 하나 만들고, Tk 메인 스레드 주기(advance_video →
update_battle_camera)에서 set_pattern·observe·next_sequence 를 부른다. next_sequence 가 돌려준 HID 시퀀스(dict 단계 목록)는
decision.run_sequence 로 BLE HID 에 제출되고, 그 Future 가 plan.future 에, 완료 시각이 plan.input_finished_at 에 채워진다
(input_finished_at 은 Future 콜백 스레드가 쓴다). 화면 판독은 battle_vision, 시퀀스 조립은 battle_inputs 를 쓴다.
좌표: 미니맵 점·흰 사각형 중심(center)은 미니맵 ROI px, 체력바·투영점은 1280×720 프레임 px, goto 는 1920×1080 데스크톱 px.
시각은 모두 time.monotonic() 초다.
"""
from collections import deque
from math import dist
from statistics import median

from .battle_inputs import BattleInputs, at_aim, join_steps, resolve_start
from .battle_vision import (
    FRAME_CENTER, VIEWPORT_SCALE, attack_cursor, desktop_cursor, mean_point, project_target, visible_enemy_group,
)
from .frame_analysis import RETREAT_DIALOG, RETREAT_MENU, RETREAT_NO_OVERLAY


# SEARCH_VIEW 는 대상 부대의 투영점이 들어와야 하는 프레임 영역 ((x 최소, x 최대), (y 최소, y 최대)) 입니다.
# 전투 화면 가운데를 넓게 잡아 키 큰 스프라이트와 투영 오차를 감당하고, 투영점이 이 안이면 화살표를 더 누르지 않습니다.
# 몬스터가 실제로 보이면(체력바가 잡히면) 탐색을 멈춘다.
SEARCH_VIEW = ((320, 960), (210, 500))
# GROUP_TRACK_RADIUS 는 미니맵 점을 어떤 부대의 직전 점들과 같은 부대로 이어 볼 최대 거리(미니맵 px)입니다.
# 부대가 움직여 방향 구역(3·6·9·12시)을 넘어가도 따라가되, 너무 먼 점(다른 것)은 잇지 않기 위해서입니다.
GROUP_TRACK_RADIUS = 18
# GROUP_ASSIGNMENT_MARGIN 은 가장 가까운 부대와 그다음 부대의 거리 차가 이보다 작으면 애매하다고 보는 기준(미니맵 px)입니다.
# 두 부대가 붙어 있을 때 한 점을 엉뚱한 부대로 옮기지 않도록, 애매한 점은 그 점이 있는 방향 구역의 부대에만 줍니다.
GROUP_ASSIGNMENT_MARGIN = .75
# BATTLE_FPS 는 전투 중 노트북에 요청하는 프레임 속도(초당 장)입니다.
# BATTLE_VISION.md 기준 현재 10 FPS 이며, decision.advance_video 와 '2프레임 동안 안 보이면' 판단(search_closer)이 이 값을 쓴다.
BATTLE_FPS = 10
# BATTLE_LIMIT_SECONDS 는 전투 진입 패킷 시점부터 퇴각을 시작할 때까지의 절대 제한 시간(초)입니다.
# 판독·입력이 어디서 막히든 전투에 무한정 머물지 않게 하는 마지막 안전장치다(README).
BATTLE_LIMIT_SECONDS = 16
# BATTLE_STALL_SECONDS 는 실제 진척(대상 쪽 시점 접근·공격 단계 완료)이 없을 때 퇴각을 시작하는 시간(초)입니다.
# 한 단계에서 같은 대기를 반복하며 16초를 다 쓰기 전에 일찍 빠져나오려는 것이다.
BATTLE_STALL_SECONDS = 6
# ARROW_AXES 는 화살표 키 → (미니맵 축 0=x·1=y, 흰 사각형 중심이 움직이는 부호) 입니다.
# 오른쪽 화살표는 시야를 +x 로, 아래 화살표는 +y 로 옮긴다고 보고, 이동량 측정과 방향 선택에 같은 표를 씁니다.
ARROW_AXES = {'right': (0, 1), 'left': (0, -1), 'down': (1, 1), 'up': (1, -1)}
# SEARCH_ARROWS 는 전투 초반 흰 사각형을 아직 한 번도 못 찾았을 때 돌아가며 누를 화살표 순서입니다.
# 좌우·상하를 번갈아 눌러 시야를 흔들어, 가장자리에 걸려 잘린 흰 사각형이 온전히 보이게 하려는 것으로 보입니다.
SEARCH_ARROWS = ('left', 'right', 'up', 'down', 'right', 'left', 'down', 'up')
# CAMERA_SETTLE 은 화살표 입력 완료 뒤, 이 시간(초) 안에 요청된 프레임은 이동 결과로 보지 않는 여유입니다.
# 입력 직후 요청한 프레임은 게임이 시점을 아직 다시 그리기 전일 수 있어, 이동 0 으로 잘못 학습하지 않게 합니다.
CAMERA_SETTLE = .035
# NO_MOVEMENT_TIMEOUT 은 입력 완료 뒤 이 시간(초)까지 시점이 움직이지 않으면 그 화살표가 막혔다고 보는 기준입니다.
# 너무 짧으면 느린 렌더링을 막힘으로, 너무 길면 막힌 방향에서 시간을 낭비한다.
NO_MOVEMENT_TIMEOUT = .24
# MIN_MOVEMENT 는 이동으로 인정할 최소 흰 사각형 이동량(미니맵 px)입니다.
# JPEG·검출 흔들림(1px 미만)을 실제 이동으로 학습하지 않으려는 값으로 보인다. 대상 쪽 접근(진척) 판정에도 같은 값을 쓴다.
MIN_MOVEMENT = .75
# FRAME_MAX_AGE 는 판단에 쓸 프레임의 최대 나이(요청 시각 기준, 초)입니다.
# 수신·해석이 밀려 0.6초 넘게 지난 화면으로 시점을 움직이면 이미 바뀐 상황에 입력하게 되므로 기다립니다.
FRAME_MAX_AGE = .6
# AIM_FRAME_MAX_AGE 는 마우스 조준 공격에 쓸 프레임의 최대 나이(초)입니다.
# 몬스터는 움직이므로 조준은 시점 이동보다 더 신선한 화면(0.2초 = 10 FPS 두 장)을 요구합니다.
AIM_FRAME_MAX_AGE = .20
# RETREAT_FRAME_TIMEOUT 은 퇴각 단계 입력 뒤 다음 화면(메뉴·확인창)을 기다리는 시간(초)입니다(확인 단계는 코드에서 2초).
# 그 안에 기대한 창이 안 보이면 같은 단계를 재시도하거나 실패로 판단합니다.
RETREAT_FRAME_TIMEOUT = 1.0
# RETREAT_ATTEMPTS 는 퇴각 한 단계를 보내는 최대 횟수(첫 시도 포함)입니다.
# 입력이 게임에 안 먹은 경우를 한 번은 다시 시도하되, 무한 반복으로 엉뚱한 메뉴를 누르지 않게 제한합니다.
RETREAT_ATTEMPTS = 2


def arrow_pulse(arrow, hold_ms):
    """arrow_pulse 는 화살표 키를 hold_ms 동안 누르고 떼는 HID 시퀀스를 만듭니다.

    keyboard 단계(고정 펄스) 대신 keydown·wait·keyup 으로 나눠, 누르는 시간 = 시점 이동량을 설정값으로 조절하기 위해서입니다.
    """
    return [{'keydown': arrow}, {'wait': hold_ms}, {'keyup': arrow}]


def movement_rate(rates, arrow):
    """movement_rate 는 화살표의 학습된 이동 속도(미니맵 px/ms)를 돌려주고, 없으면 같은 축 반대 화살표의 값을 씁니다.

    반대 방향도 이동 속도는 같다고 보고, 아직 눌러 보지 않은 방향도 진척 추정을 할 수 있게 합니다. 둘 다 없으면 None.
    """
    coordinate, sign = ARROW_AXES[arrow]
    return rates.get(arrow) or next((rates[key] for key, value in ARROW_AXES.items()
                                     if value == (coordinate, -sign) and key in rates), None)


def plan_approach(projected, rates, blocked, hold_ms, *, search_closer=False, camera_center=None):
    """plan_approach 는 대상 투영점을 보이는 영역 안으로 끌어오기 위해 누를 화살표 하나를 고릅니다.

    가장자리 여유를 두고 예측 대상을 보이는 영역으로 밀되, 한 번에 한 번만 눌러 새 프레임으로 결과를 확인하려는 설계입니다.
    projected 는 프레임 px, rates 는 {화살표: px/ms}, blocked 는 직전에 움직이지 않은 화살표 집합.
    선택 우선순위: 막히지 않은 화살표 → 영역을 더 많이 벗어난 축 → 예상 진척이 큰 것.
    search_closer 면 SEARCH_VIEW 대신 화면 중앙 ±80px 을 목표로 삼는다(예측상 보여야 하는데 체력바가 안 보일 때).
    반환: (arrow, hold_ms, rate) 또는 이미 영역 안이면 None. hold_ms 는 바꾸지 않고, rate 는 기록용이다.
    """
    candidates = []
    for arrow, (coordinate, sign) in ARROW_AXES.items():
        origin = FRAME_CENTER[coordinate]
        low, high = (origin - 80, origin + 80) if search_closer else SEARCH_VIEW[coordinate]
        edge = high if sign > 0 else low
        # 이 방향 가장자리를 넘은 거리를 미니맵 px 로 바꾼다(화살표 이동 속도와 같은 단위).
        overflow = (projected[coordinate] - edge) * sign / VIEWPORT_SCALE[coordinate]
        if overflow <= 0:
            continue
        rate = movement_rate(rates, arrow)
        progress = min(overflow, rate * hold_ms) if rate else overflow
        # min() 으로 고르므로 False(막히지 않음)가 먼저, 큰 값을 우선하려는 항목은 음수로 넣는다.
        inward = camera_center is not None and ((117, 61)[coordinate] - camera_center[coordinate]) * sign > 0
        candidates.append((arrow in blocked, -overflow, -progress, not inward, arrow, rate))
    if candidates:
        _, _, _, _, arrow, rate = min(candidates)
        return arrow, hold_ms, rate


class BattleCamera:
    """BattleCamera 는 전투 하나(key)의 진행 상태를 들고, 매 주기 다음 HID 입력을 결정하는 상태 기계입니다.

    입력 하나를 보낸 뒤에는 그 입력이 끝난 다음에 요청된 새 프레임을 보고서야 다음 입력을 정해, 화면과 어긋난 연속 입력을 막습니다.
    흐름: 배치 확정(set_pattern) → 시작 시퀀스 → 대상마다 [시점 이동 반복 → 조준 공격(+시점 복귀)] → 퇴각(open→click→confirm).
    모든 메서드는 Tk 메인 스레드에서 불린다.
    """

    def __init__(self, key, now, settings=None, *, entered_at=None):
        """__init__ 은 전투 하나의 상태를 초기화하고 절대 제한 시각을 정합니다.

        entered_at(전투 진입 패킷 시각)을 주면 그 시각부터 제한 시간을 세어, 배치 판독이 늦어도 제한이 밀리지 않게 합니다.
        settings 는 BattleInputs(UI 와 공유)이며, 매 입력 때 data 를 다시 읽어 저장 즉시 반영된다.
        """
        self.key = key
        self.battle_deadline = (now if entered_at is None else entered_at) + BATTLE_LIMIT_SECONDS
        self.settings = settings if settings is not None else BattleInputs()
        # --- 배치·대상 ---
        # direction: 내 방향(3·6·9·12). groups: 처리할 상대 방향 순서(None=배치 미확정).
        self.direction = None
        self.groups = None
        # own_center: 시작 때 내 부대 점 평균(전투 내내 조준 기준으로 고정). allies: 지금 추적 중인 내 부대 점.
        self.own_center = None
        self.allies = ()
        # index: 지금 처리 중인 groups 의 위치. target·approach: 마지막 공격 대상 미니맵 위치와 내 부대 기준 상대 벡터(진단용).
        self.index = 0
        self.target = None
        self.approach = None
        # candidate_groups: {방향: {'candidates': 시작 점들, 'guide': 현재 평균, 'points': 이번 프레임 점, 'reference': 마지막으로 본 점}}
        self.candidate_groups = {}
        # tracked_at: observe 가 마지막으로 반영한 프레임 시각(같은 프레임 중복 반영 방지).
        self.tracked_at = 0
        # last_aim: 마지막 판단의 진단 정보 dict(decision 이 trace 에 기록).
        self.last_aim = None
        self.started = False
        self.finished = False
        # --- 입력 진행 ---
        # future: 제출한 HID 시퀀스의 Future. input_finished_at: 그 입력이 끝난 시각(콜백 스레드가 씀).
        self.future = None
        self.input_finished_at = None
        # after: 이 시각 이후에 요청된 프레임만 새 정보로 본다(입력 완료 시각 또는 마지막으로 소비한 프레임 시각).
        self.after = 0
        # --- 시점 이동 학습 ---
        # rates: {화살표: 최근 3회 px/ms}. pending_movement: (화살표, hold_ms, 이전 중심, 이전 프레임 시각) 측정 대기.
        self.rates = {}
        self.pending_movement = None
        self.last_feedback = None
        self.blocked_arrows = set()
        # hidden_since: 대상 체력바가 안 보이기 시작한 프레임 시각.
        self.hidden_since = None
        # return_check·home_center: 시점 복귀 뒤 위치를 진단하는 값(decision 이 씀).
        self.return_check = None
        self.home_center = None
        # --- 퇴각 ---
        # retreat_stage: None·'open'·'click'·'confirm'·'failed'. retreat_input_ok: 직전 퇴각 입력이 HID 에서 성공했는지.
        self.retreat_stage = None
        self.retreat_attempts = 0
        self.retreat_sent_at = 0
        self.retreat_input_ok = False
        # last_progress: 마지막 진척 시각(정체 감시 기준).
        self.last_progress = now if entered_at is None else entered_at
        # --- 공격 ---
        # attack_pending: 공격 시퀀스 제출 후 완료 대기. attack_started: 공격 효과 입력(E·클릭 등)이 이미 나갔는지.
        self.attack_pending = False
        self.attack_sequence = None
        self.attack_started = False
        self.attack_retries = 0
        self.attack_returning = False
        # timeout_reason: 퇴각을 유발한 감시 사유. 한 번 정해지면 다음 입력 경계에서 퇴각을 시작한다.
        self.timeout_reason = None
        self.retreat_request_logged = False
        # retreat_at_limit: 퇴각이 절대 제한 시각 이후에 시작됐는지(그렇다면 제한 시각 재시도를 하지 않는다).
        self.retreat_at_limit = False
        self.search_index = 0
        # center_seen: 이 전투에서 흰 사각형을 한 번이라도 찾았는지(초반 탐색 화살표를 멈춘다).
        self.center_seen = False
        self.detail = '전투 패턴 읽기'

    def set_pattern(self, direction, groups, allies, observation=None):
        """set_pattern 은 확정된 배치로 공격 순서와 상대 부대 후보군을 정합니다.

        순서는 내 방향에서 시계 방향, 정반대(6칸 차이) 부대는 마지막이다(README 의 전투 패턴). 후보군을 시작 프레임 점으로 고정해 이후 추적의 출발점으로 삼습니다.
        observation 은 (프레임 시각, 흰 사각형 중심, {방향: [미니맵 점]}) 이다.
        """
        self.direction = direction
        remaining = [slot for slot in (3, 6, 9, 12) if slot in groups and slot != direction]
        # 정렬 키: (정반대인가, 내 방향에서 시계 방향으로 몇 시 뒤인가).
        self.groups = tuple(sorted(remaining, key=lambda slot: ((slot - direction) % 12 == 6,
                                                              (slot - direction) % 12)))
        if observation is None:
            return
        stamp, center, opening = observation
        self.tracked_at = stamp
        self.home_center = center
        self.center_seen = center is not None
        self.allies = tuple(allies or opening.get(direction, ()))
        # 내 부대 점이 없으면 조준 기준을 못 정하므로 후보군도 만들지 않는다.
        if not self.allies:
            return
        self.own_center = mean_point(self.allies)
        for slot in self.groups:
            points = tuple(opening.get(slot, ()))
            if points:
                self.candidate_groups[slot] = {'candidates': points, 'guide': mean_point(points),
                                               'points': points, 'reference': points}

    def observe(self, observation):
        """observe 는 새 프레임의 미니맵 점을 각 부대의 직전 점들에 가장 가까운 쪽으로 배정해 부대를 추적합니다.

        판독기가 방향 구역으로 나눠 준 점을 그대로 쓰면 부대가 구역을 넘는 순간 다른 부대로 바뀌므로, 거리 기반으로 다시 묶습니다.
        이번 프레임에 점이 없는 부대는 마지막 reference·guide 를 유지한다.
        """
        if observation is None:
            return
        stamp, center, groups = observation
        if stamp <= self.tracked_at:
            return
        self.tracked_at = stamp
        self.center_seen |= center is not None
        if self.home_center is None:
            self.home_center = center
        if not self.candidate_groups:
            return
        references = {slot: group['reference'] for slot, group in self.candidate_groups.items()}
        # 내 부대도 기준에 넣어, 내 점이 상대 부대로 잘못 배정되지 않게 한다.
        references[self.direction] = self.allies
        seen = {slot: [] for slot in references}
        for sector, points in groups.items():
            for point in points:
                # 각 부대 기준 점들 중 가장 가까운 점까지의 거리로 부대를 줄 세운다.
                ranked = sorted((min(dist(point, old) for old in cloud), slot)
                                for slot, cloud in references.items())
                nearest, owner = ranked[0]
                if nearest > GROUP_TRACK_RADIUS:
                    continue
                nearby = [slot for distance, slot in ranked if distance - nearest < GROUP_ASSIGNMENT_MARGIN]
                # 후보가 하나면 그 부대로, 여럿이면 점이 있는 방향 구역이 후보에 있을 때만 그 구역 부대로 준다(아니면 버린다).
                if len(nearby) == 1 or sector in nearby:
                    seen[owner if len(nearby) == 1 else sector].append(point)
        self.allies = tuple(seen[self.direction]) or self.allies
        for slot, group in self.candidate_groups.items():
            group['points'] = points = tuple(seen[slot])
            if points:
                group['reference'] = points
                group['guide'] = mean_point(points)

    def measure_movement(self, stamp, center):
        """measure_movement 는 직전 화살표 입력 전후의 흰 사각형 중심을 비교해 이동 속도를 배우거나 막힘을 기록합니다.

        맵 배율·게임 반응이 전투마다 달라 고정 속도로 계획하면 어긋나므로, 매 입력의 실제 결과로 다시 배웁니다.
        반환: 측정이 끝났으면 True, 아직 움직임을 기다려야 하면 False(NO_MOVEMENT_TIMEOUT 전에 이동이 안 보인 경우).
        """
        arrow, hold_ms, before, before_stamp = self.pending_movement
        axis, sign = ARROW_AXES[arrow]
        delta = tuple(b - a for a, b in zip(before, center))
        movement = delta[axis] * sign
        # 누른 축으로 MIN_MOVEMENT 이상 움직이고, 다른 축 흔들림이 max(3px, 이동량의 절반) 이하일 때만 유효한 표본이다.
        usable = (movement >= MIN_MOVEMENT
                  and abs(delta[1 - axis]) <= max(3, movement * .5))
        if not usable and stamp < self.after + NO_MOVEMENT_TIMEOUT:
            return False
        sample = movement / hold_ms if usable else None
        if usable:
            self.rates.setdefault(arrow, deque(maxlen=3)).append(sample)
            # 어느 방향이든 움직였으면 이전 막힘 기록은 지형이 바뀐 것으로 보고 지운다.
            self.blocked_arrows.clear()
            group = self.candidate_groups.get(self.groups[self.index]) if self.groups else None
            # 대상 안내점에 MIN_MOVEMENT 이상 가까워졌을 때만 진척으로 쳐서 정체 감시를 미룬다.
            if group and dist(before, group['guide']) - dist(center, group['guide']) >= MIN_MOVEMENT:
                self.last_progress = max(stamp, self.last_progress)
        else:
            self.blocked_arrows.add(arrow)
        self.last_feedback = {
            'arrow': arrow, 'hold_ms': hold_ms, 'before': before, 'after': center, 'delta': delta,
            'before_requested_at': before_stamp, 'after_requested_at': stamp,
            'sample_px_per_ms': sample, 'rates_px_per_ms': self.movement_rates(),
            'sample_px_per_press': movement if usable else None,
        }
        self.pending_movement = None
        return True

    def movement_rates(self):
        """movement_rates 는 화살표별 최근 표본의 중앙값 속도(미니맵 px/ms)를 돌려줍니다.

        한 번 튄 표본(프레임 지연 등)에 휘둘리지 않도록 평균 대신 최근 3개의 중앙값을 씁니다.
        """
        return {key: median(values) for key, values in self.rates.items()}

    def retreat_input_ready(self, stage, mouse_ready, keys_ready):
        """retreat_input_ready 는 퇴각 단계 stage 의 시퀀스가 쓰는 입력 장치(BLE 마우스·키보드)가 연결돼 있는지 돌려줍니다.

        연결되지 않은 장치로 보낸 입력은 사라지고 재시도 횟수만 소모하므로, 필요한 장치가 붙을 때까지 기다리게 합니다.
        각 단계의 첫 키(명령 이름)만 보고 판단한다.
        """
        commands = {next(iter(step)) for step in self.settings.data['retreat'][stage]}
        return ((mouse_ready or not commands.intersection({'goto', 'click', 'mousedown', 'mouseup'}))
                and (keys_ready or not commands.intersection({'keyboard', 'keyboard_string', 'keydown', 'keyup'})))

    def finish(self, reason, now, *, mouse_ready=True, keys_ready=True):
        """finish 는 전투 진행을 끝내고 퇴각 첫 단계('open', 기본 Esc) 시퀀스를 돌려줍니다.

        퇴각 입력 장치가 아직 없으면 finished 를 세우지 않고 None 을 돌려, 다음 주기에 같은 사유로 다시 시도하게 합니다.
        """
        if not self.retreat_input_ready('open', mouse_ready, keys_ready):
            self.detail = f'{reason} · 퇴각 입력 장치 연결 대기'
            return None
        self.finished = True
        self.retreat_at_limit |= now >= self.battle_deadline
        self.attack_pending = False
        self.pending_movement = None
        return self.send_retreat_step('open', now, reason)

    def retry_retreat_at_limit(self, now):
        """retry_retreat_at_limit 는 제한 시각 전에 실패한 퇴각을, 절대 제한 시각이 되면 한 번 더 시작하게 합니다.

        정체 등으로 일찍 시작한 퇴각이 실패한 채 전투에 남아 있지 않게 하는 마지막 재시도이며, 이미 제한 이후 퇴각이었으면 하지 않습니다.
        반환: 재시도를 준비했으면 True(다음 next_sequence 가 finish 로 다시 들어간다).
        """
        if self.retreat_stage != 'failed' or self.retreat_at_limit or now < self.battle_deadline:
            return False
        self.finished = False
        self.timeout_reason = f'전투 진입 후 {BATTLE_LIMIT_SECONDS}초 경과 · 퇴각 재시도'
        self.retreat_request_logged = False
        return True

    def send_retreat_step(self, stage, now, detail):
        """send_retreat_step 은 퇴각 단계 stage 를 기록하고 그 시퀀스 사본을 돌려줍니다.

        같은 단계를 다시 보내면 시도 횟수를 올리고 다른 단계면 1 로 되돌려, RETREAT_ATTEMPTS 를 단계별로 셉니다.
        사본을 돌려 UI 가 설정을 바꿔도 제출된 시퀀스가 변하지 않게 한다.
        """
        self.retreat_attempts = self.retreat_attempts + 1 if self.retreat_stage == stage else 1
        self.retreat_stage = stage
        self.retreat_sent_at = now
        self.retreat_input_ok = False
        self.detail = detail
        return self.settings.data['retreat'][stage].copy()

    def next_retreat(self, observation, now, mouse_ready, keys_ready):
        """next_retreat 는 퇴각 중 화면 판독(메뉴·확인창)을 보고 다음 퇴각 단계·재시도·실패를 정합니다.

        Esc·클릭·Enter 가 게임에 먹었는지는 화면으로만 알 수 있으므로, 단계마다 기대한 창이 보일 때 다음 단계로 넘어갑니다.
        observation 은 (프레임 시각, RETREAT_* 문구) 또는 None. 반환은 보낼 시퀀스 또는 None.
        '퇴각 확인(confirm)' 뒤의 성공은 전투 종료 패킷으로 decision 이 판단하므로 여기서는 기다리기만 한다.
        """
        stage = self.retreat_stage
        if stage == 'failed':
            return None
        after = max(self.after, self.retreat_sent_at)
        status = None
        # 마지막 입력 이후에 요청됐고 FRAME_MAX_AGE 이내인 화면만 현재 상태로 믿는다.
        if observation is not None:
            stamp, view = observation
            if stamp > after and now - stamp <= FRAME_MAX_AGE:
                status = view
        elapsed = now - after
        # 게임이 창을 그릴 시간을 주려고 단계 사이에 설정 간격(retreat_gap_ms)을 둔다.
        if elapsed < self.settings.data['retreat_gap_ms'] / 1000:
            return None
        # 확인창이 보이면 메뉴 단계를 건너뛰어서라도 바로 확인으로 간다.
        if stage != 'confirm' and status == RETREAT_DIALOG:
            if self.retreat_input_ready('confirm', mouse_ready, keys_ready):
                return self.send_retreat_step('confirm', now, '퇴각 확인창 감지 · Enter')
            self.detail = '퇴각 확인창 감지 · 입력 장치 연결 대기'
            return None
        if stage == 'open' and status == RETREAT_MENU:
            if self.retreat_input_ready('click', mouse_ready, keys_ready):
                return self.send_retreat_step('click', now, '퇴각 메뉴 감지 · 중앙 좌클릭')
            self.detail = '퇴각 메뉴 감지 · 입력 장치 연결 대기'
            return None
        # 기대한 창이 아직 안 보이면 시간 초과까지 기다린다. Enter 뒤에는 전투 종료 패킷을 2초까지 기다린다.
        if elapsed < (2 if stage == 'confirm' else RETREAT_FRAME_TIMEOUT):
            return None
        # 감시(와치독) 퇴각은 영상이 끊긴 상태에서 일어날 수 있다. 그때는 화면 확인 없이,
        # 직전 Esc·클릭이 HID 에서 성공했을 때만 다음 단계로 넘어간다.
        fallback = {'open': ('click', '중앙 좌클릭'), 'click': ('confirm', 'Enter')}.get(stage)
        if status is None and fallback and self.retreat_input_ok and self.timeout_reason:
            next_stage, label = fallback
            if self.retreat_input_ready(next_stage, mouse_ready, keys_ready):
                return self.send_retreat_step(next_stage, now, f'퇴각 화면 수신 시간 초과 · {label}')
            self.detail = f'퇴각 화면 수신 시간 초과 · {label} 입력 장치 연결 대기'
            return None
        if self.retreat_attempts < RETREAT_ATTEMPTS:
            # HID 전송 자체가 실패했고 화면도 없으면 같은 단계를 다시 보낸다.
            if not self.retreat_input_ok and status is None and self.retreat_input_ready(stage, mouse_ready, keys_ready):
                return self.send_retreat_step(stage, now, '퇴각 입력 실패 · 같은 단계 재시도')
            # 아래 셋은 화면으로 '이전 단계가 아직 그대로' 임이 확인된 경우에만 같은 입력을 한 번 더 보낸다.
            if stage == 'open' and status == RETREAT_NO_OVERLAY and self.retreat_input_ready(stage, mouse_ready, keys_ready):
                return self.send_retreat_step('open', now, '퇴각 메뉴 미검출 · Esc 재시도')
            if stage == 'click' and status == RETREAT_MENU and self.retreat_input_ready(stage, mouse_ready, keys_ready):
                return self.send_retreat_step('click', now, '퇴각 메뉴가 열려 있음 · 좌클릭 재시도')
            if stage == 'confirm' and status == RETREAT_DIALOG and self.retreat_input_ready(stage, mouse_ready, keys_ready):
                return self.send_retreat_step('confirm', now, '퇴각 확인창이 열려 있음 · Enter 재시도')
        # 재시도할 근거가 없거나 횟수를 다 썼다. 원인별 문구를 남기고 멈춘다(제한 시각 재시도는 retry_retreat_at_limit).
        self.retreat_stage = 'failed'
        if not keys_ready and status == RETREAT_DIALOG:
            self.detail = '퇴각 실패 · 확인창 감지 후 BLE 키보드 연결 대기 시간 초과'
        elif stage in ('open', 'click') and status == RETREAT_MENU and not mouse_ready:
            self.detail = '퇴각 실패 · 메뉴 확인 후 BLE 마우스 연결 대기 시간 초과'
        elif status is None and stage != 'confirm':
            self.detail = '퇴각 실패 · 입력 후 유효한 화면을 받지 못함'
        else:
            self.detail = {'open': '퇴각 실패 · Esc 입력 후 시스템 메뉴 미검출',
                           'click': '퇴각 실패 · 좌클릭 후 확인창 미검출',
                           'confirm': '퇴각 결과 미확인 · Enter 후 전투 종료 패킷 없음'}[stage]
        return None

    def stalled(self, now):
        """stalled 는 퇴각 전인데 BATTLE_STALL_SECONDS 동안 진척이 없었는지 돌려줍니다.

        같은 대기 문구를 반복하며 제한 시간을 다 쓰지 않도록 정체를 따로 감시합니다.
        """
        return not self.finished and now >= self.last_progress + BATTLE_STALL_SECONDS

    def retreat_trigger(self, now):
        """retreat_trigger 는 지금 퇴각을 시작해야 할 사유 문구를 돌려주고, 없으면 None 입니다.

        사유를 한 곳에서 정해 decision(감시 로그·입력 취소)과 next_sequence(퇴각 시작)가 같은 판단을 쓰게 합니다.
        우선순위: 이미 정해진 timeout_reason → 절대 제한 시간 → 정체.
        """
        if self.finished:
            return None
        if self.timeout_reason:
            return self.timeout_reason
        if now >= self.battle_deadline:
            return f'전투 진입 후 {BATTLE_LIMIT_SECONDS}초 경과'
        if self.stalled(now):
            return f'{BATTLE_STALL_SECONDS}초간 진행 없음 · {self.detail}'
        return None

    def remaining_attack_steps(self, result):
        """remaining_attack_steps 는 중간에 실패한 공격 시퀀스에서 아직 보내지 않은 단계만 돌려줍니다.

        공격 키(E 등)가 이미 나갔다면 처음부터 다시 보내면 공격이 두 번 들어가므로, 남은 단계만 이어서 보냅니다.
        반환: 효과 입력이 하나도 안 나갔으면 None(공격을 버리고 새 프레임으로 다시 계획), 아니면 남은 단계 목록(빈 목록 가능).
        남은 단계에 이동(goto) 없이 클릭이 먼저 나오면 마지막 조준 위치로 이동하는 단계를 앞에 붙인다.
        """
        sequence = self.attack_sequence
        completed = result.steps_completed
        if any(report['step'] == completed and report['accepted'] and report['pressed']
               for report in getattr(result, 'reports', ())):
            # 누름은 전송됐고 뗌에서 실패한 단계는 이미 게임에 효과가 났다고 보고 완료로 센다.
            completed += 1
        effect = {'keyboard', 'keydown', 'click', 'mousedown', 'keyboard_string'}
        self.attack_started |= any(effect.intersection(step) for step in sequence[:completed])
        if not self.attack_started:
            return None
        remaining = sequence[completed:]
        for step in remaining:
            if 'goto' in step:
                break
            if {'click', 'mousedown', 'mouseup'}.intersection(step):
                # 재시도 사이에 커서가 움직였을 수 있으므로 클릭 전에 마지막 조준 좌표로 다시 옮긴다.
                position = next(step for step in reversed(sequence[:completed]) if 'goto' in step)
                remaining = join_steps([position], remaining)
                break
        return remaining

    def next_sequence(self, observation, now, *, mouse_ready=True, keys_ready=True, retreat_view=None, scene=None):
        """next_sequence 는 이번 주기에 보낼 HID 시퀀스를 정해 돌려주고, 보낼 것이 없으면 None 입니다(detail 에 이유).

        입력 완료 처리·퇴각 감시·시작 시퀀스·시점 이동·조준 공격을 한 함수에서 순서대로 판단해, 한 번에 입력 하나만 진행되게 합니다.
        observation: (프레임 요청 시각, 흰 사각형 중심 또는 None, {방향: 점}) 또는 None.
        retreat_view: (프레임 시각, RETREAT_* 문구) 또는 None. scene: battle_vision.BattleScene 또는 None.
        mouse_ready·keys_ready: BLE 절대좌표 마우스·키보드 구독 여부.
        """
        trigger = self.retreat_trigger(now)
        if trigger:
            self.timeout_reason = trigger
        # 1) 앞서 제출한 입력이 있으면 끝날 때까지 기다리고, 끝났으면 결과를 반영한다.
        if self.future is not None:
            if not self.future.done():
                return None
            future, self.future = self.future, None
            completed_at = self.input_finished_at if self.input_finished_at is not None else now
            self.input_finished_at = None
            # 입력이 끝난 뒤 요청된 프레임만 그 입력의 결과로 본다.
            self.after = max(self.after, completed_at)
            if trigger:
                return self.finish(f'{trigger} · Esc', now, mouse_ready=mouse_ready, keys_ready=keys_ready)
            result = future.result()
            if self.finished:
                self.retreat_input_ok = result.ok
                waiting = {'open': '시스템 메뉴', 'click': '확인창', 'confirm': '전투 종료 패킷'}
                name = waiting[self.retreat_stage]
                prefix = '퇴각 입력 실패' if not result.ok else '퇴각'
                self.detail = f'{prefix} · {name} 확인 대기'
                return self.next_retreat(retreat_view, now, mouse_ready, keys_ready)
            if not result.ok:
                self.pending_movement = None
                self.detail = 'BLE 입력 실패 · 새 미니맵 대기'
                repeat = self.remaining_attack_steps(result) if self.attack_pending else None
                if repeat is None:
                    # 공격이 아니었거나 공격 효과가 안 나갔다: 새 프레임으로 처음부터 다시 계획한다.
                    self.attack_pending = False
                    self.attack_sequence = None
                    return None
                if repeat:
                    # 남은 단계 재시도는 2회까지. 그 이상이면 입력 경로가 불안정하다고 보고 퇴각한다.
                    if self.attack_retries >= 2:
                        return self.finish('공격 후 남은 입력 실패 · 퇴각', now,
                                           mouse_ready=mouse_ready, keys_ready=keys_ready)
                    self.attack_retries += 1
                    self.attack_sequence = repeat
                    self.detail = '공격 이후 남은 입력 재시도'
                    return repeat
                # repeat 가 빈 목록이면 실패한 것은 마지막 뗌뿐이라 공격은 끝난 것으로 보고 아래로 내려간다.
            if self.attack_pending:
                # 공격(+시점 복귀)이 끝났다. 다음 대상으로 넘어가며 대상별 상태를 비운다.
                self.index += 1
                self.attack_pending = False
                self.attack_sequence = None
                self.target = self.approach = None
                self.last_aim = None
                self.hidden_since = None
                self.blocked_arrows.clear()
                self.last_progress = now
                self.detail = '시점 복귀 입력 완료 · 새 프레임 대기' if self.attack_returning else '마지막 공격 대기 완료'
            else:
                self.detail = '입력 완료 · 새 프레임 대기'
        # 2) 퇴각 중이면 퇴각 단계만 진행한다.
        if self.finished:
            return self.next_retreat(retreat_view, now, mouse_ready, keys_ready)
        if trigger:
            return self.finish(f'{trigger} · Esc', now, mouse_ready=mouse_ready, keys_ready=keys_ready)
        self.observe(observation)
        if self.attack_pending:
            return None
        if not self.groups:
            self.detail = '전투 패턴 읽기' if self.groups is None else '미니맵에서 상대 부대 확인 대기'
            return None
        # 4) 모든 대상을 처리했으면 퇴각한다.
        if self.index == len(self.groups):
            return self.finish('모든 대상 처리 완료 · Esc', now, mouse_ready=mouse_ready, keys_ready=keys_ready)
        # 5) 시작 시퀀스(기본 Q·6·inward 우클릭)는 마우스가 필요하므로 연결을 기다려 한 번만 보낸다.
        if not self.started:
            if not mouse_ready:
                self.detail = '전투 시작 · BLE 마우스 연결 대기'
                return None
            self.started = True
            self.detail = f'{self.direction}시 · 전투 시작 시퀀스'
            arrow = {3: 'left', 6: 'up', 9: 'right', 12: 'down'}[self.direction]
            default = join_steps(arrow_pulse(arrow, 100), resolve_start([{'goto': 'inward'}], self.direction))
            opening = self.settings.data.get('opening', {}).get(str(self.direction), default)
            return join_steps(opening, resolve_start(self.settings.data['start'], self.direction))

        # 6) 현재 대상: 새롭고 신선한 프레임, 온전한 흰 사각형이 있어야 판단한다.
        direction = self.groups[self.index]
        inputs = self.settings.data['targets'][self.index]
        if observation is None:
            return None
        captured_after, center, _ = observation
        if captured_after <= self.after:
            return None
        if now - captured_after > FRAME_MAX_AGE:
            self.detail = f'{direction}시 · 프레임이 600ms 이상 지연됨'
            return None
        if center is None:
            self.detail = f'{direction}시 · 흰 테두리 전체 확인 대기'
            return None
        waiting_for_motion = False
        if self.pending_movement:
            before_stamp = self.pending_movement[3]
            # 아직 입력 완료가 반영되지 않았거나(after ≤ 이전 프레임) 입력 직후 CAMERA_SETTLE 안의 프레임이면 측정하지 않는다.
            if self.after <= before_stamp or captured_after <= self.after + CAMERA_SETTLE:
                self.detail = f'{direction}시 · 화살표 입력 후 시점 확인 대기'
                return None
            waiting_for_motion = not self.measure_movement(captured_after, center)
        if waiting_for_motion:
            self.detail = f'{direction}시 · 화살표 입력 후 시점 확인 대기'
            return None
        self.after = captured_after
        group = self.candidate_groups.get(direction)
        self.last_aim = {'direction': direction, 'center': center, 'own_center': self.own_center,
                         'health_bars': len(scene.bars) if scene is not None else 0}
        if group is None:
            self.detail = f'{direction}시 · 진입 프레임에서 후보군 미검출'
            return None
        guide = group['guide']
        self.last_aim.update(candidate_points=group['candidates'], minimap_guide=guide,
                             live_group_points=group['points'])
        if scene is not None and scene.center_overlay:
            self.detail = f'{direction}시 · 화면 중앙 가림 · 조준 대기'
            return None
        # 내 부대와 다른 상대 부대의 점은 대상 체력바 연관에서 제외한다.
        excluded = self.allies + tuple(point for slot, other in self.candidate_groups.items() if slot != direction
                                       for point in other['reference'])
        visual = visible_enemy_group(scene, center, group['reference'], excluded)
        if visual is None:
            # 7) 대상 체력바가 안 보이면 미니맵 예측 위치 쪽으로 화살표를 한 번 누른다.
            if self.hidden_since is None:
                self.hidden_since = captured_after
            projected = project_target(center, guide)
            self.last_aim['projected_group_guide'] = projected
            # 두 프레임(0.2초) 넘게 안 보이면 영역을 중앙 ±80px 로 좁혀 더 가깝게 끌어온다.
            move = plan_approach(projected, self.movement_rates(), self.blocked_arrows, inputs['pan_ms'],
                                 search_closer=captured_after - self.hidden_since >= 2 / BATTLE_FPS, camera_center=center)
            if move is None:
                self.detail = f'{direction}시 · 후보군 화면 내 체력바 확인 대기'
                return None
            return self.move_camera(move, center, captured_after, direction, now)

        # 8) 대상이 보인다: 내 부대 쪽으로 lead_px 당긴 지점에 마우스를 옮기고 공격 시퀀스를 보낸다.
        self.hidden_since = None
        own_screen = project_target(center, self.own_center)
        lead_px = inputs['lead_px']
        offset = self.settings.data.get('hp_offset_px', 100) / 1.5
        aim_center = (visual.center[0], sum(bar.rect[1]+bar.rect[3] for bar in visual.bars)/len(visual.bars)+offset)
        if not (160<=aim_center[0]<1120 and 0<=aim_center[1]<610):
            self.detail = f'{direction}시 · 보정 조준점이 전투 화면 밖'
            return None
        desktop_target = desktop_cursor(aim_center)
        x, y = attack_cursor(own_screen, aim_center, lead_px)
        self.last_aim.update(target=visual.position, matched_health_bars=[bar.rect for bar in visual.bars],
                             screen_target=aim_center,
                             desktop_target=desktop_target, desktop_aim=(x, y), lead_px=lead_px,
                             applied_lead_px=round(dist(desktop_target, (x, y)), 1),
                             aim_segment=(own_screen, aim_center),
                             screen_roi_age_ms=round((now - captured_after) * 1000, 1),
                             association_error_minimap_px=round(visual.association_error, 2))
        if now - captured_after > AIM_FRAME_MAX_AGE:
            self.detail = f'{direction}시 · 최신 전투 화면 대기'
            return None
        if not mouse_ready:
            self.detail = f'{direction}시 · 마우스 조준을 위한 BLE 마우스 연결 대기'
            return None
        self.target = visual.position
        self.approach = tuple(target - own for target, own in zip(self.target, self.own_center))
        self.pending_movement = None
        self.attack_pending = True
        self.last_progress = now
        # 시점 복귀는 다음 대상이 남아 있을 때만 붙인다(마지막 대상 뒤에는 바로 퇴각).
        self.attack_returning = bool(inputs['return']) and self.index + 1 < len(self.groups)
        sequence = at_aim(inputs['attack'], (x, y))
        self.detail = f'{self.index + 1}번째 · {direction}시 · 앞 {lead_px}px ({x},{y}) · 공격 시퀀스'
        if self.attack_returning:
            sequence = join_steps(sequence, inputs['return'])
            self.detail += ' → 시점 복귀'
        self.attack_sequence = sequence
        self.attack_started = False
        self.attack_retries = 0
        return sequence

    def move_camera(self, move, center, stamp, direction, now):
        """move_camera 는 고른 화살표 입력을 측정 대기(pending_movement)로 기록하고 그 펄스 시퀀스를 돌려줍니다.

        입력 전 흰 사각형 중심과 프레임 시각을 남겨 두어야 다음 프레임에서 실제 이동량을 재고 속도를 배울 수 있습니다.
        now 는 받지만 쓰지 않는다(호출 형태를 맞춘 것으로 보인다).
        """
        arrow, hold_ms, rate = move
        self.pending_movement = arrow, hold_ms, center, stamp
        self.last_aim.update(arrow=arrow, hold_ms=hold_ms, rate_px_per_ms=rate,
                             rates_px_per_ms=self.movement_rates(), steering='미니맵으로 시야 확보')
        self.detail = f'{direction}시 · 대상이 보이도록 {arrow} {hold_ms}ms → 새 프레임 확인'
        return arrow_pulse(arrow, hold_ms)
