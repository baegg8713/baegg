"""일반 필드 자동 사냥 정책입니다: 전투모드 준비, 포만감 회복, 가장 가까운 몬스터 우클릭.

계층: 해석·판단. DecisionRuntime.advance 가 Tk 폴링(12~100ms)마다 Hunter.tick 을 부르고,
Hunter 는 패킷으로 만든 상태(state.CharacterState·world.GameState)와 화면 매핑(mapping.ScreenMapping)을 읽어
HID 시퀀스를 native_hid.NativeHidController.submit_sequence 로 제출합니다. 제출 결과(Future)는 다음 틱에 거둡니다.
부르는 것: algorithms.nearest_index(후보 선택), targeting.exclusion_reason(후보 제외 규칙), hid_sequence.validate_sequence.
tick 의 반환값은 로그로 남길 문구(없으면 None)이고, 화면 표시용 현재 사유는 self.reason 에 둡니다.
"""
import json
import math
import random
from collections import Counter
from pathlib import Path

from hid_sequence import validate_sequence
from .algorithms import nearest_index
from .world import is_monster
from .targeting import exclusion_reason
from .state import Phase

# SATIETY_SEQUENCE 는 포만감 회복에 쓰는 사용자 작성 시퀀스 JSON(pi/포만감.json)입니다.
# 코드에 넣지 않고 시퀀스 편집기로 만든 파일을 매번 읽어 써서, 앱을 고치지 않고 회복 동작을 바꿀 수 있게 합니다.
SATIETY_SEQUENCE = Path(__file__).resolve().parents[2] / '포만감.json'
# COMBAT_SETUP 은 전투모드가 켜진 것을 확인한 뒤 한 번 누르는 키(F)입니다.
# README 에 따르면 전투모드 확인 후 F 를 눌러야 몬스터 선택을 시작합니다. 전투모드 epoch 마다 한 번만 보냅니다.
COMBAT_SETUP = [{'keyboard': 'f'}]
# FIELD_RECOVERY_PREFIX 는 필드에서 오래 전투가 없을 때 포만감 시퀀스 앞에 붙이는 입력(Esc → 2초 → Esc → 250ms)입니다.
# 열린 창·메뉴가 클릭을 가로막아 사냥이 멈춘 상태를 풀려는 것으로 보입니다. 대기 단위는 ms 입니다.
FIELD_RECOVERY_PREFIX = [{'keyboard': 'esc'}, {'wait': 2000}, {'keyboard': 'esc'}, {'wait': 250}]
# FIELD_IDLE_SECONDS 는 일반 필드에서 전투 진입 없이 이 시간(초, 5분)이 지나면 복구 시퀀스를 실행하는 기준입니다.
# 사냥이 어떤 이유로든 막혔을 때 사람 개입 없이 다시 움직이게 하려는 장치입니다.
FIELD_IDLE_SECONDS = 300
# MODE_RETRY_SECONDS 는 전투모드 패킷을 받기 전 A 키를 다시 누르는 최소 간격(초)입니다.
# A 는 전투모드를 켜고 끄는 키로 보이며, 패킷 확인 전에 연타하면 켰다 껐다를 반복할 수 있어 간격을 둡니다.
MODE_RETRY_SECONDS = 3
# CLICK_INTERVAL_SECONDS·CLICK_JITTER_SECONDS 는 자동 우클릭 제출 간격의 평균과 ± 폭(초)입니다.
# 0.9~1.1초에서 매번 균등 추첨한다(사용자 요청). 고정 주기를 피한다.
CLICK_INTERVAL_SECONDS = 1.0
CLICK_JITTER_SECONDS = .1


class MonsterSignature(tuple):
    """MonsterSignature 는 유형 서명 (type_code, subtype) 튜플에 이름(name)을 덧붙인 값입니다.
    비교·표시는 예전 튜플과 같고, 같은 종류 판정(types_match)만 이름을 함께 본다.
    """
    def __new__(cls, type_code, subtype, name=""):
        signature = super().__new__(cls, (type_code, subtype))
        signature.name = name
        return signature


def types_match(signature, base):
    """types_match 는 두 유형 서명이 같은 종류의 몬스터인지 봅니다.
    이름이 같으면 같은 종류, 유형 코드가 다르면 다른 종류, 하위 유형을 한쪽이라도 모르면 같은 종류로 본다.
    하위 유형을 늦게 받은 같은 몬스터가 (68, None)·(68, 5) 로 갈려 자동 우클릭이 멈추던 것을 막는다.
    """
    name, base_name = getattr(signature, "name", ""), getattr(base, "name", "")
    if name and name == base_name:
        return True
    if signature[0] != base[0]:
        return False
    return signature[1] is None or base[1] is None or signature[1] == base[1]


def monster_type(entity):
    """monster_type 은 몬스터의 유형 서명 (type_code, subtype) 을 돌려주고, 유저이거나 유형을 모르면 None 입니다.
    자동 우클릭은 처음 클릭한 몬스터와 같은 유형만 계속 노리므로, 유형 비교에 쓰는 한 가지 형태를 정해 둡니다.
    """
    if entity.type_code is not None and is_monster(entity):
        return MonsterSignature(entity.type_code, entity.subtype, entity.name or "")
    return None


class Hunter:
    """Hunter 는 일반 필드 자동 입력의 상태(진행 중 제출, 대상, 유형 기준, 타이머)를 들고 틱마다 다음 행동을 정합니다.
    HID 는 한 번에 시퀀스 하나만 받으므로(busy) future 하나로 진행 중 입력을 추적하고, 끝난 결과를 보고 다음 판단을 합니다.
    시간 인자: now 는 unix 초(패킷 시각과 비교), monotonic 은 time.monotonic()(간격·타이머용). Tk 스레드에서만 쓰입니다.
    """

    def __init__(self):
        """__init__ 은 자동 사냥을 끈 상태로 모든 타이머·기준을 비웁니다.
        enabled 는 UI 의 "자동 우클릭 켜기"가 DecisionRuntime.start_hunting 을 통해 켭니다.
        """
        self.enabled = False
        self.next_click = 0.0  # 다음 우클릭을 제출할 수 있는 monotonic 시각
        self.next_candidate_log = 0.0  # 후보 없음 사유를 다시 로그로 남길 monotonic 시각(2초 간격)
        self.future = None  # 진행 중인 HID 제출의 Future
        self.future_character = None  # 그 제출을 만든 캐릭터 키(state, session, player)
        self.target_id = None  # 진행 중 우클릭의 대상 객체 ID(우클릭이 아니면 None)
        self.target_type = None
        self.last_clicked_type = None  # 이후 우클릭을 제한하는 유형 기준
        self.last_confirmed_battle = None
        self.field_idle_since = None  # 마지막 전투 이후 필드에 머문 시작 monotonic 시각
        self.observed_battle = None
        self.min_satiety = 0  # 0 이면 최소 포만감 검사를 끔
        self.field_action = None  # 진행 중 제출의 종류: ('mode'|'prepare'|'feed'|'recovery', 값) 또는 None(우클릭)
        self.field_character = None
        self.mode_next = 0.0  # A 키를 다시 보낼 수 있는 monotonic 시각
        self.mode_setup_after = 0.0  # A 입력 후 F 를 보내기 전 기다리는 monotonic 시각
        self.prepared_epoch = None  # F 를 보낸 전투모드 epoch
        self.satiety_chance = 0.0  # 이미 추첨한 포만감 구간의 확률(같은 구간에서 다시 추첨하지 않음)
        self.reason = '자동 사냥 꺼짐'

    def stop(self, hid):
        """stop 은 자동 사냥을 끄고 진행 중인 HID 시퀀스를 취소합니다.
        취소 결과(future)는 비우지 않습니다. 다음 tick 이 완료를 거둬야 run_sequence 가 "자동 입력 중단 완료"를 확인할 수 있습니다.
        hid 가 None(블루투스 미시작)일 수 있습니다.
        """
        self.enabled = False
        self.field_idle_since = None
        if hid:
            hid.cancel_sequence()

    def submit_field(self, hid, sequence, action, reason):
        """submit_field 는 우클릭이 아닌 필드 준비·회복 시퀀스를 제출하고 action 으로 종류를 기억합니다.
        결과를 거둘 때 action 에 따라 전투모드 준비 완료·포만감 처리 같은 후속 상태를 바꿉니다.
        jitter=False: 사람 흉내 지연을 넣지 않고 시퀀스의 대기값 그대로 실행합니다. 반환값은 로그용 reason 입니다.
        """
        self.future = hid.submit_sequence(sequence, jitter=False)
        self.future_character = self.field_character
        self.field_action = action
        self.reason = reason
        return reason

    def prepare_field(self, state, hid, status, monotonic):
        """prepare_field 는 본캐릭터 전투모드를 켜고(A) 전투모드 epoch 마다 F 를 한 번 보내 사냥을 준비합니다.
        전투모드가 꺼져 있거나 미확인이면 우클릭해도 전투가 시작되지 않으므로 준비가 끝날 때까지 우클릭을 막습니다.
        제출했으면 로그 문구를, 아니면 None 을 돌려줍니다. 준비 완료 여부는 호출자가 prepared_epoch 로 판단합니다.
        """
        if state.combat is not True:
            if not status.get('keyboard'):
                self.reason = '전투모드 확인 대기 · BLE 키보드 연결 필요'
            else:
                self.reason = '전투모드 확인 대기 · 본캐릭터 패킷'
                if monotonic >= self.mode_next:
                    self.mode_next = monotonic + MODE_RETRY_SECONDS
                    return self.submit_field(hid, [{'keyboard': 'a'}], ('mode', None),
                                             'A 입력 · 전투모드 패킷 대기')
            return

    def recover_satiety(self, satiety, hid, status):
        """recover_satiety 는 포만감 구간에 따라 확률로 포만감 회복 시퀀스를 제출합니다.
        구간: 2000 이하 50%, 1000 미만 80%, 500 미만 100%. 매 틱 추첨하면 결국 항상 실행되므로, 더 높은 확률 구간에 처음 들어설 때만 한 번 추첨합니다.
        포만감이 회복되어 확률이 낮아지면 기준도 낮춰 다음 하락 때 다시 추첨합니다. 제출·미선택이면 로그 문구, 아니면 None 입니다.
        """
        if satiety is None:
            return
        chance = 1.0 if satiety < 500 else .8 if satiety < 1000 else .5 if satiety <= 2000 else 0.0
        if chance <= self.satiety_chance:
            # 같은 구간이거나 회복되어 낮아진 경우: 기준만 따라 내리고 추첨하지 않는다.
            self.satiety_chance = chance
            return
        if not status.get('keyboard') or not status.get('absolute_mouse'):
            # 기준을 올리지 않아 연결되면 다음 틱에 다시 시도한다.
            self.reason = '포만감 시퀀스 대기 · BLE 키보드와 마우스 연결 필요'
            return
        self.satiety_chance = chance
        if chance < 1 and random.random() >= chance:
            self.reason = f'포만감 {satiety} · {chance:.0%} 회복 추첨 미선택'
            return self.reason
        sequence = self.satiety_sequence()
        return self.submit_field(hid, sequence, ('feed', None),
                                 f'포만감 {satiety} · {chance:.0%} 회복 시퀀스 실행')

    def satiety_sequence(self):
        """satiety_sequence 는 포만감.json 을 읽어 1920×1080 기준으로 검증한 시퀀스를 돌려줍니다.
        실행 중에도 사용자가 파일을 고칠 수 있어 매번 다시 읽고, 잘못된 파일은 제출 전에 예외로 드러나게 합니다.
        utf-8-sig: Windows 편집기가 붙인 BOM 을 허용합니다.
        """
        sequence = json.loads(SATIETY_SEQUENCE.read_text(encoding='utf-8-sig'))
        validate_sequence(sequence, 1920, 1080)
        return sequence

    def tick(self, state, mapping, hid, status, now, monotonic):
        """tick 은 지난 제출 결과를 거두고, 필드 조건을 확인한 뒤 필요한 입력 하나를 제출합니다.
        HID 가 한 번에 하나만 실행하므로 한 틱에 최대 한 건만 제출하고, 우선순위는 5분 복구 → 포만감 → 전투모드 준비 → 우클릭입니다.
        반환값은 로그로 남길 문구(없으면 None)이며, 현재 대기 사유는 항상 self.reason 에 남깁니다.
        status 는 BLE 상태 dict(keyboard·absolute_mouse 구독 여부), now 는 unix 초, monotonic 은 time.monotonic() 입니다.
        """
        w = state.world
        # 캡처마다 state 객체가 새로 만들어지므로(DecisionRuntime.start_capture) state 자체도 키에 넣어 캡처 단위로 구분한다.
        character = (state, w.session, w.player)
        if character != self.field_character:
            # 다른 캐릭터·세션·캡처의 유형 기준과 타이머는 이어 쓰지 않는다.
            self.field_character = character
            self.last_clicked_type = None
            self.last_confirmed_battle = None
            self.field_idle_since = None
            self.observed_battle = None
            self.next_click = 0.0
            self.next_candidate_log = 0.0
            self.prepared_epoch = None
            self.satiety_chance = self.mode_next = self.mode_setup_after = 0.0
        # 전투 중이거나 새 전투가 있었으면 필드 정체 타이머를 다시 시작한다.
        if w.battle or state.battle_number != self.observed_battle:
            self.observed_battle = state.battle_number
            self.field_idle_since = None
        if self.future is not None and self.future.done():
            # 끝난 제출 결과를 거둔다. 다음 판단에 쓸 값을 꺼낸 뒤 바로 비워 같은 결과를 두 번 처리하지 않는다.
            future, self.future = self.future, None
            same_character = self.future_character == character
            self.future_character = None
            action, self.field_action = self.field_action, None
            target_id, self.target_id = self.target_id, None
            target_type, self.target_type = self.target_type, None
            try:
                result = future.result()
                reports = getattr(result, 'reports', ())
                click_report = (f'우클릭 대상 {target_id:04X} · 유형 {target_type} · 보고서 {json.dumps(reports)}'
                                if target_id is not None else '')
                # 시퀀스가 실패로 끝나도 마우스 버튼 누름 보고서가 로컬 D-Bus 에 수락됐으면 게임에는 클릭이 갔을 수 있다.
                pressed = any(report.get('channel') == 'absolute mouse' and report.get('pressed')
                              and report.get('accepted') for report in reports)
                if target_type is not None and same_character and (result.ok or pressed):
                    # 첫 우클릭이 나간 유형을 기준으로 삼아 이후 같은 유형만 노린다.
                    self.last_clicked_type = target_type
                if not result.ok and result.status == 'cursor_unconfirmed' and target_id is not None and not pressed:
                    # 커서가 목표에 도착했는지 노트북에서 확인하지 못해 클릭을 보내지 않은 경우: 이번 한 건만 건너뛰고 1초 뒤 다시 고른다.
                    self.next_click = max(self.next_click, monotonic + 1)
                    self.reason = f'커서 확인 대기 · 이번 우클릭 건너뜀 · {result.error}'
                    return self.reason
                if not result.ok and result.status != 'cancelled':
                    # failed·busy 등은 입력 경로 문제일 수 있어 자동 사냥을 끈다(취소는 의도한 중단이라 유지).
                    self.stop(hid)
                    self.reason = f'HID {result.status}: {result.error}'
                    if click_report:
                        self.reason += f' · {click_report}'
                    return self.reason
                if action is None:
                    # 우클릭 결과(또는 취소). 우클릭은 field_action 이 None 이다.
                    self.reason = f'HID {"completed" if result.ok else result.status} · {click_report}'
                    return self.reason
                elif action[0] == 'mode' and same_character:
                    # A 를 보낸 뒤 전투모드 패킷이 올 시간을 1초 주고 나서 F 를 보낸다.
                    self.mode_setup_after = monotonic + 1.0
                elif action[0] == 'prepare' and result.ok and same_character:
                    self.prepared_epoch = action[1]
                elif action[0] in ('feed', 'recovery') and result.ok:
                    if action[0] == 'recovery' and same_character:
                        # 방금 회복했으므로 현재 구간에서 포만감 추첨을 한 번 건너뛰게 한다.
                        self.satiety_chance = 1
                    timings = getattr(result, 'step_timings', ())
                    return f'포만감 입력 완료 · {json.dumps(timings)}'
            except Exception as error:
                self.stop(hid)
                self.reason = str(error)
                return self.reason
        # 수동으로 시작한 전투라도 서버 신호로 상대 유형을 확인했으면 그 유형을 새 우클릭 기준으로 삼는다(전투마다 한 번).
        if state.battle_target is not None and state.battle_number != self.last_confirmed_battle:
            self.last_confirmed_battle = state.battle_number
            ident, signature = state.battle_target
            known = state.world.entities.get(ident) if hasattr(state, "world") else None
            signature = MonsterSignature(signature[0], signature[1], known.name if known else "")
            if signature != self.last_clicked_type:
                self.last_clicked_type = signature
                # 이전 기준으로 고른 우클릭이 진행 중이면 취소한다.
                if self.future is not None and self.target_id is not None:
                    hid.cancel_sequence()
                self.reason = f'최근 전투 대상 {ident:04X} · 자동 우클릭 기준 {signature}'
                return self.reason
        if not self.enabled:
            return None
        if self.future is not None and self.future_character != character:
            hid.cancel_sequence()
            self.reason = '진행 입력 취소 · 캐릭터 변경'
            return None
        if self.future is not None and self.target_id is not None:
            target = state.world.entities.get(self.target_id)
            # "최근 0.5초 이동"은 고를 때만 보는 규칙이다. 커서 이동~클릭 대기가 그 창을 넘길 수 있으므로
            # 진행 중에는 대상이 사라졌거나 유형이 바뀌었거나 전투/대기 신호가 생긴 경우만 취소한다.
            excluded = ('객체 제거 또는 유형 변경' if target is None or monster_type(target) != self.target_type
                        else w.battle_exclusion_reason(self.target_id, now))
            if excluded:
                hid.cancel_sequence()
                reason = f'진행 입력 취소 · {excluded}'
                # 취소 결과가 올 때까지 매 틱 같은 로그가 쌓이지 않게 처음 한 번만 돌려준다.
                if reason != self.reason:
                    self.reason = reason
                    return reason
                return None
        phase = state.phase(now)
        if state.checking_whisper:
            # 사용자가 귓속말을 확인하는 동안(UI 수동 전환)은 입력을 보내지 않는다.
            if self.future is not None:
                hid.cancel_sequence()
            self.reason = '대기 · 귓속말 확인 중'
            return None
        # 일반 필드 조건: 캡처 중·연결 유지·필드 확인·본캐 확인·생존·전투/대기 아님·전투종료 표시(1초) 이후.
        field = (state.capturing and not state.connection_closed and state.field_confirmed
                 and w.player is not None and not state.dead and not w.battle
                 and w.waiting_since is None and monotonic >= state.ended_until)
        if not field:
            if self.future is not None:
                hid.cancel_sequence()
            self.reason = f'대기: {phase.value}'
            return None
        if self.field_idle_since is None:
            self.field_idle_since = monotonic
        if self.future is not None:
            # 우클릭은 FIELD_READY 에서만 유효하다. 준비·회복 시퀀스는 단계와 무관하게 끝까지 둔다.
            if self.target_id is not None and phase != Phase.FIELD_READY:
                hid.cancel_sequence()
            self.reason = 'HID 입력 실행 중'
            return None
        if (monotonic - self.field_idle_since >= FIELD_IDLE_SECONDS
                and all(status.get(key) for key in ('absolute_mouse', 'keyboard'))):
            self.field_idle_since = monotonic
            return self.submit_field(hid, FIELD_RECOVERY_PREFIX + self.satiety_sequence(), ('recovery', None),
                                     '일반 필드 5분간 전투 없음 · Esc → 2초 → Esc → 포만감 회복')
        message = self.recover_satiety(w.satiety, hid, status)
        if message:
            return message
        message = self.prepare_field(state, hid, status, monotonic)
        # 준비 시퀀스를 냈거나 아직 이번 epoch 의 F 를 못 보냈거나 전투모드가 아니면 우클릭하지 않는다.
        if message or state.combat is not True:
            return message
        if phase != Phase.FIELD_READY or not all(status.get(key) for key in ('absolute_mouse', 'keyboard')):
            self.reason = (f'대기: {phase.value}' if phase != Phase.FIELD_READY
                           else '대기 · BLE 키보드와 마우스 연결 필요')
            return None
        if monotonic < self.next_click:
            self.reason = f'다음 클릭까지 {self.next_click-monotonic:.1f}초'
            return None
        own = w.entities.get(w.player)
        if not own or own.x is None or own.y is None:
            self.reason = f'대기: 내 객체 ID {w.player}의 좌표가 없습니다.'
            return None
        if self.min_satiety and (w.satiety is None or w.satiety < self.min_satiety):
            self.reason = f'대기: 포만감 {w.satiety}, 설정한 최소값 {self.min_satiety} (0으로 설정하면 검사 끔)'
            return None
        # 후보를 모으면서 제외 사유별 개수를 센다(후보가 없을 때 왜 없는지 로그로 보이기 위해).
        candidates = []
        monsters = outside = busy = unmoving = users = unknown_types = 0
        other_types = Counter()
        for ident, entity in w.entities.items():
            if ident == w.player:
                continue
            if not is_monster(entity):
                users += 1
                continue
            monsters += 1
            target_type = monster_type(entity)
            if target_type is None:
                unknown_types += 1
                continue
            if self.excluded_type(target_type):
                other_types[target_type] += 1
                continue
            excluded = exclusion_reason(w,ident,entity,now)
            if excluded:
                if w.battle_exclusion_reason(ident,now): busy += 1
                else: unmoving += 1
                continue
            try:
                screen = mapping.click_target(own.x,own.y,entity.x,entity.y)
            except ValueError as error:
                # 보정 자체가 없으면 모든 후보가 같은 이유로 실패하므로 바로 대기 사유로 돌려준다.
                if mapping.x_coeff is None:
                    self.reason = f'대기: {error}'
                    return None
                outside += 1
                continue
            candidates.append((entity.x, entity.y, ident, screen, target_type))
        if not candidates:
            self.reason = (f'대기: 몬스터 후보 {monsters} · 이전 유형 {self.last_clicked_type} '
                           f'· 다른 유형 {other_types.total()} · 유형 미확인 {unknown_types} '
                           f'· 전투/대기 제외 {busy} · 이동 조건/좌표 미달 {unmoving} · 화면 밖 {outside} · 유저 제외 {users}')
            # 로그 폭주를 막으려고 2초에 한 번만 로그 문구를 돌려준다(상위 8개 다른 유형 포함).
            if monotonic >= self.next_candidate_log:
                self.next_candidate_log = monotonic + 2
                types = ', '.join(f'{signature} ×{count}' for signature, count in other_types.most_common(8))
                return f'{self.reason} · 다른 유형 목록 {types}' if types else self.reason
            return None
        # 거리는 게임 좌표 유클리드 거리, 동점이면 객체 ID 가 작은 쪽(nearest_index 의 보조 순위).
        selected = nearest_index((own.x, own.y), [candidate[:3] for candidate in candidates])
        mx, my, ident, (x, y), target_type = candidates[selected]
        distance = math.hypot(mx - own.x, my - own.y)
        self.target_id = ident
        self.target_type = target_type
        # 커서 이동 → 80ms 대기 → 우클릭(click 1 = 오른쪽 버튼, hid_sequence.BUTTONS). goto 뒤 클릭 전에 C++ 쪽이 커서 도착을 확인한다.
        self.future = hid.submit_sequence([{'goto':{'x':x,'y':y}}, {'wait':80}, {'click':1}], jitter=False)
        self.future_character = character
        self.next_click = monotonic + random.uniform(CLICK_INTERVAL_SECONDS - CLICK_JITTER_SECONDS,
                                                      CLICK_INTERVAL_SECONDS + CLICK_JITTER_SECONDS)
        self.reason = f'대상 {ident:04X} · 유형 {target_type} · 거리 {distance:.1f} · 우클릭 ({x}, {y})'
        return self.reason

    def excluded_type(self, signature):
        """excluded_type 은 유형 서명이 현재 우클릭 기준과 맞지 않으면 그 사유를, 맞으면 None 을 돌려줍니다.
        첫 우클릭(또는 최근 전투 상대)과 같은 유형만 노려, 사냥 대상이 다른 몬스터로 번지지 않게 합니다. 기준이 없으면 모든 유형을 허용합니다.
        DecisionRuntime.entity_rows 도 객체 목록의 판정 표시에 씁니다.
        """
        if signature is None:
            return '몬스터 유형 미확인'
        if self.last_clicked_type is not None and not types_match(signature, self.last_clicked_type):
            return f'이전 우클릭 유형 {self.last_clicked_type}과 다름'
        return None
