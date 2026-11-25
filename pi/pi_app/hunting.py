"""Field preparation, satiety recovery, and nearest-monster clicks."""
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

SATIETY_SEQUENCE = Path(__file__).resolve().parents[1] / '포만감.json'
COMBAT_SETUP = [{'keyboard': 'f'}]
FIELD_RECOVERY_PREFIX = [{'keyboard': 'esc'}, {'wait': 2000}, {'keyboard': 'esc'}, {'wait': 250}]
FIELD_IDLE_SECONDS = 300
MODE_RETRY_SECONDS = 3
CLICK_INTERVAL_SECONDS = .75
CLICK_JITTER_SECONDS = .05


def monster_type(entity):
    if entity.type_code is not None and is_monster(entity):
        return entity.type_code, entity.subtype
    return None


class Hunter:
    def __init__(self):
        self.enabled = False
        self.next_click = 0.0
        self.next_candidate_log = 0.0
        self.future = None
        self.future_character = None
        self.target_id = None
        self.target_type = None
        self.last_clicked_type = None
        self.last_confirmed_battle = None
        self.field_idle_since = None
        self.observed_battle = None
        self.min_satiety = 0
        self.field_action = None
        self.field_character = None
        self.mode_next = 0.0
        self.mode_setup_after = 0.0
        self.prepared_epoch = None
        self.satiety_chance = 0.0
        self.reason = '자동 사냥 꺼짐'

    def stop(self, hid):
        self.enabled = False
        self.field_idle_since = None
        if hid:
            hid.cancel_sequence()

    def submit_field(self, hid, sequence, action, reason):
        self.future = hid.submit_sequence(sequence, jitter=False)
        self.future_character = self.field_character
        self.field_action = action
        self.reason = reason
        return reason

    def prepare_field(self, state, hid, status, monotonic):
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
        if self.prepared_epoch != state.combat_epoch:
            if not status.get('keyboard'):
                self.reason = '전투모드 준비 대기 · BLE 키보드 연결 필요'
            elif monotonic >= self.mode_setup_after:
                return self.submit_field(hid, COMBAT_SETUP, ('prepare', state.combat_epoch),
                                         '본캐릭터 전투모드 확인 · F')
            return

    def recover_satiety(self, satiety, hid, status):
        if satiety is None:
            return
        chance = 1.0 if satiety < 500 else .8 if satiety < 1000 else .5 if satiety <= 2000 else 0.0
        if chance <= self.satiety_chance:
            self.satiety_chance = chance
            return
        if not status.get('keyboard') or not status.get('absolute_mouse'):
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
        sequence = json.loads(SATIETY_SEQUENCE.read_text(encoding='utf-8-sig'))
        validate_sequence(sequence, 1920, 1080)
        return sequence

    def tick(self, state, mapping, hid, status, now, monotonic):
        w = state.world
        character = (state, w.session, w.player)
        if character != self.field_character:
            self.field_character = character
            self.last_clicked_type = None
            self.last_confirmed_battle = None
            self.field_idle_since = None
            self.observed_battle = None
            self.next_click = 0.0
            self.next_candidate_log = 0.0
            self.prepared_epoch = None
            self.satiety_chance = self.mode_next = self.mode_setup_after = 0.0
        if w.battle or state.battle_number != self.observed_battle:
            self.observed_battle = state.battle_number
            self.field_idle_since = None
        if self.future is not None and self.future.done():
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
                pressed = any(report.get('channel') == 'absolute mouse' and report.get('pressed')
                              and report.get('accepted') for report in reports)
                if target_type is not None and same_character and (result.ok or pressed):
                    self.last_clicked_type = target_type
                if not result.ok and result.status == 'cursor_unconfirmed' and target_id is not None and not pressed:
                    self.next_click = max(self.next_click, monotonic + 1)
                    self.reason = f'커서 확인 대기 · 이번 우클릭 건너뜀 · {result.error}'
                    return self.reason
                if not result.ok and result.status != 'cancelled':
                    self.stop(hid)
                    self.reason = f'HID {result.status}: {result.error}'
                    if click_report:
                        self.reason += f' · {click_report}'
                    return self.reason
                if action is None:
                    self.reason = f'HID {"completed" if result.ok else result.status} · {click_report}'
                    return self.reason
                elif action[0] == 'mode' and same_character:
                    self.mode_setup_after = monotonic + 1.0
                elif action[0] == 'prepare' and result.ok and same_character:
                    self.prepared_epoch = action[1]
                elif action[0] in ('feed', 'recovery') and result.ok:
                    if action[0] == 'recovery' and same_character:
                        self.satiety_chance = 1
                    timings = getattr(result, 'step_timings', ())
                    return f'포만감 입력 완료 · {json.dumps(timings)}'
            except Exception as error:
                self.stop(hid)
                self.reason = str(error)
                return self.reason
        if state.battle_target is not None and state.battle_number != self.last_confirmed_battle:
            self.last_confirmed_battle = state.battle_number
            ident, signature = state.battle_target
            if signature != self.last_clicked_type:
                self.last_clicked_type = signature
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
            # Movement freshness is a selection rule. A short cursor-to-click
            # wait can run past that window while the target still exists.
            excluded = ('객체 제거 또는 유형 변경' if target is None or monster_type(target) != self.target_type
                        else w.battle_exclusion_reason(self.target_id, now))
            if excluded:
                hid.cancel_sequence()
                reason = f'진행 입력 취소 · {excluded}'
                if reason != self.reason:
                    self.reason = reason
                    return reason
                return None
        phase = state.phase(now)
        if state.checking_whisper:
            if self.future is not None:
                hid.cancel_sequence()
            self.reason = '대기 · 귓속말 확인 중'
            return None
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
        if message or self.prepared_epoch != state.combat_epoch or state.combat is not True:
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
            if monotonic >= self.next_candidate_log:
                self.next_candidate_log = monotonic + 2
                types = ', '.join(f'{signature} ×{count}' for signature, count in other_types.most_common(8))
                return f'{self.reason} · 다른 유형 목록 {types}' if types else self.reason
            return None
        selected = nearest_index((own.x, own.y), [candidate[:3] for candidate in candidates])
        mx, my, ident, (x, y), target_type = candidates[selected]
        distance = math.hypot(mx - own.x, my - own.y)
        self.target_id = ident
        self.target_type = target_type
        self.future = hid.submit_sequence([{'goto':{'x':x,'y':y}}, {'wait':80}, {'click':1}], jitter=False)
        self.future_character = character
        self.next_click = monotonic + random.uniform(CLICK_INTERVAL_SECONDS - CLICK_JITTER_SECONDS,
                                                      CLICK_INTERVAL_SECONDS + CLICK_JITTER_SECONDS)
        self.reason = f'대상 {ident:04X} · 유형 {target_type} · 거리 {distance:.1f} · 우클릭 ({x}, {y})'
        return self.reason

    def excluded_type(self, signature):
        if signature is None:
            return '몬스터 유형 미확인'
        if self.last_clicked_type is not None and signature != self.last_clicked_type:
            return f'이전 우클릭 유형 {self.last_clicked_type}과 다름'
        return None
