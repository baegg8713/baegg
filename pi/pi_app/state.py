"""Packet reducer and explicit character state machine."""
from enum import Enum
from dataclasses import replace
import time
from packet_monitor_core import MONSTER_TYPE_CANDIDATES
from .world import GameState, is_typed_monster


BATTLE_END_KINDS = ('battle_end_candidate', 'battle_end_notice_candidate', 'battle_result_snapshot_candidate')
REJECTION_NOTICE_SECONDS = 5


class Phase(str, Enum):
    UNKNOWN = "확인 중"
    OFFLINE = "캡처 중지 / 연결 종료"
    FIELD_READY = "일반 필드 · 전투 가능"
    FIELD_UNCONFIRMED = "일반 필드 · 전투모드 미수신"
    FIELD_BLOCKED = "일반 필드 · 전투 불가"
    WAITING = "전투 대기"
    BATTLE = "전투"


class CharacterState:
    def __init__(self):
        self.world = GameState()
        self.combat = None
        self.combat_epoch = 0
        self.capturing = False
        self.last_packet = 0
        self.field_confirmed = False
        self.field_position = None
        self.in_battle_cycle = False
        self.connection_closed = False
        self.peer = None
        self.login_step = '접속 확인 중'
        self.rejected = False
        self.rejection_notice = None
        self.rejection_notice_until = 0
        self.dead = False
        self.checking_whisper = False
        self.battle_number = 0
        self.battle_target = None
        self.battle_started_at = None
        self.battle_entered_monotonic = None
        self.pattern = None
        self.ended_until = 0

    def field_return_signal(self, fields):
        """Look for general-field monster records even when a result is absent."""
        kind = fields.get('kind')
        w = self.world
        if kind == 'entity_position_updates':
            for update in fields.get('updates', ()):
                ident = update['entity_id'] & 0xFFFF
                prior = w.entities.get(ident)
                if ident != w.player and (ident & 0x8000 or (prior and is_typed_monster(prior))):
                    return ident
        elif kind in ('entity_detail_candidate', 'entity_container_candidate'):
            details = ([fields] if kind == 'entity_detail_candidate' else
                       fields.get('embedded_entities', []) + fields.get('compact_entities', []))
            for detail in details:
                ident = detail['entity_id'] & 0xFFFF
                if ident != w.player and detail.get('type_raw') in MONSTER_TYPE_CANDIDATES:
                    return ident
        return None

    def finish_battle(self):
        w = self.world
        w.battle = False
        w.waiting_since = None
        self.field_confirmed = True
        self.battle_started_at = None
        self.battle_entered_monotonic = None
        if self.in_battle_cycle:
            self.ended_until = time.monotonic() + 1
            self.pattern = None
            w.entities.clear()
            if w.player is not None and self.field_position is not None:
                w.entities[w.player] = replace(self.field_position)
            self.in_battle_cycle = False

    def apply(self, record):
        fields = record.get('decoded') or {}
        kind = fields.get('kind')
        if (record.get('direction') == 'C2S' and record.get('server_port') == 8000
                and kind == 'battle_rejection_notice_candidate'):
            self.rejection_notice = tuple(fields['values_raw'])
            self.rejection_notice_until = time.monotonic() + REJECTION_NOTICE_SECONDS
            return
        if (record.get('direction') == 'C2S' and record.get('server_port') == 8000
                and record.get('session') == self.world.session
                and kind == 'battle_start_request_candidate'
                and self.field_confirmed and not self.world.battle):
            self.world.waiting_since = record['unix_s']
            self.in_battle_cycle = True
            self.ended_until = 0
        if record.get('direction') != 'S2C' or record.get('server_port') != 8000:
            return
        w = self.world
        old_session = w.session
        old_player = w.player
        own_before = w.entities.get(w.player)
        was_battle = w.battle
        end_evidence = None
        if self.field_confirmed and not w.battle and w.waiting_since is None and own_before and own_before.x is not None:
            self.field_position = replace(own_before)
        if (was_battle and old_session == record.get('session') and self.battle_started_at is not None
                and record['unix_s'] > self.battle_started_at and record['unix_s'] >= self.last_packet):
            field_entity = self.field_return_signal(fields)
            if field_entity is not None:
                end_evidence = dict(source=kind, opcode=record.get('opcode'), field_entity=field_entity)
                # Restore field state before applying the first field packet,
                # so its positions survive and containers can populate objects.
                self.finish_battle()
                w.opponents.clear()
                w.opponent_entries = None
                w.pending_roster.clear()
        if kind in BATTLE_END_KINDS and old_session == record.get('session') and (was_battle or self.in_battle_cycle):
            end_evidence = dict(source=kind, opcode=record.get('opcode'))
            # A result can be the first end signal and already carry fresh field objects.
            self.finish_battle()
        w.apply(record)
        if w.session != record.get('session'):
            return
        self.last_packet = record['unix_s']
        self.connection_closed = False
        self.peer = tuple(record.get(k) for k in ('src','sport','dst','dport'))
        if old_player != w.player:
            self.combat = None
        if old_session != w.session or kind in ('character_selection_candidate', 'map_transition_candidate'):
            self.rejected = self.dead = self.checking_whisper = False
            self.pattern = None
            self.ended_until = 0
            self.login_step = '현재 접속 중'
            self.combat = None
            self.field_confirmed = False
            self.field_position = None
            self.in_battle_cycle = False
            self.battle_started_at = None
            self.battle_entered_monotonic = None
            self.battle_target = None
        if kind == 'secondary_login_screen_candidate':
            self.login_step = '2차 로그인 화면'
        elif kind == 'character_selection_candidate':
            self.login_step = '캐릭터 선택 화면'
        elif kind in ('secondary_login_transition_candidate', 'game_entry_candidate'):
            self.login_step = '현재 접속 중'
        if kind == 'battle_rejection_response':
            self.rejected = True
            w.waiting_since = None
            self.field_confirmed = self.field_position is not None or self.field_confirmed
            self.in_battle_cycle = False
        if w.battle and not was_battle:
            self.battle_number += 1
            self.battle_target = w.confirmed_battle_target(record['unix_s'])
            self.battle_started_at = record['unix_s']
            captured_at = record.get('captured_monotonic')
            self.battle_entered_monotonic = time.monotonic() if captured_at is None else captured_at
            self.pattern = None
            self.rejected = False
        if kind == 'combat_mode' and w.player is not None and fields['entity_id'] & 0xFFFF == w.player:
            if fields['combat'] and self.combat is not True:
                self.combat_epoch += 1
            self.combat = fields['combat']
            if self.combat:
                self.rejected = False
        if kind == 'battle_wait_signal_candidate' and w.player is not None and fields['entity_id'] & 0xFFFF == w.player:
            w.waiting_since = record['unix_s']
            self.in_battle_cycle = True
            self.field_confirmed = False
        if kind in ('battle_entry_candidate', 'battle_roster_candidate') and (w.battle or w.waiting_since is not None):
            self.field_confirmed = False
            self.in_battle_cycle = True
        if kind in BATTLE_END_KINDS:
            if end_evidence is None:
                self.finish_battle()
            # A result may carry a newer field location. Repeated end/result
            # packets must not erase newly received field monsters.
            own_detail = next((d for d in fields.get('embedded_entities', []) + fields.get('compact_entities', [])
                               if w.player is not None and d['entity_id'] & 0xFFFF == w.player
                               and 'x_candidate' in d and 'y_candidate' in d), None)
            if own_detail:
                w.position(w.player, own_detail['x_candidate'], own_detail['y_candidate'], record['unix_s'])
        own = w.entities.get(w.player)
        if kind in ('entity_position_updates', 'entity_detail_candidate', 'entity_container_candidate', 'map_transition_candidate'):
            if own and own.seen == record['unix_s'] and own.x is not None:
                self.field_confirmed = True
        if self.field_confirmed and not w.battle and w.waiting_since is None and own and own.x is not None:
            self.field_position = replace(own)
        return end_evidence

    def phase(self, now=None):
        now = time.time() if now is None else now
        w = self.world
        if not self.capturing or self.connection_closed:
            return Phase.OFFLINE
        if self.dead:
            return Phase.FIELD_BLOCKED
        if w.battle:
            return Phase.BATTLE
        if self.blocked_reason():
            return Phase.FIELD_BLOCKED
        if w.waiting_since is not None:
            return Phase.WAITING
        if not self.field_confirmed:
            return Phase.UNKNOWN
        if self.combat is None:
            return Phase.FIELD_UNCONFIRMED
        return Phase.FIELD_READY if self.combat else Phase.FIELD_BLOCKED

    def blocked_reason(self):
        if self.dead:
            return '본캐릭터 사망'
        if self.world.satiety == 0:
            return '포만감 0'
        if self.rejected:
            return '전투 거부 패킷'
        return ''

    def rejection_notice_tag(self):
        if (self.capturing and not self.connection_closed and self.rejection_notice is not None
                and time.monotonic() < self.rejection_notice_until):
            first, second = self.rejection_notice
            return f'[전투 거부({first},{second})]'
        return ''

    def display(self, video_detail=''):
        phase = self.phase()
        if phase in (Phase.UNKNOWN, Phase.OFFLINE):
            detail = self.login_step
            if video_detail == '거상 창 없음':
                detail = video_detail
            elif not self.capturing or self.connection_closed:
                detail = phase.value
            return '게임 접속 시도 중', detail
        if phase == Phase.BATTLE:
            if self.pattern:
                return '전투', self.pattern
            return '전투 패턴 읽기', video_detail or '미니맵 수신 대기'
        if phase == Phase.WAITING:
            return '전투 대기', '전투 필드 진입 대기'
        if phase == Phase.FIELD_BLOCKED:
            return '전투 불가', self.blocked_reason() or '전투모드 꺼짐'
        if time.monotonic() < self.ended_until:
            return '전투종료', '필드 복귀'
        if self.checking_whisper:
            return '전투 가능 상태 대기중', '귓속말 확인 중'
        return '전투 가능', ''
