"""패킷 리듀서와 명시적인 캐릭터 상태 머신입니다.

계층: 해석·판단. 해석된 패킷 레코드를 공유 월드 모델(world.GameState)에 넘기고,
그 위에 자기 캐릭터의 단계(접속·필드·전투 대기·전투·전투 불가)와 전투 주기(번호·시작 시각·패턴)를 관리한다.
호출자: decision.DecisionRuntime(apply_record → CharacterState.apply, display), hunting.Hunter(phase 등).
UI 는 dead·checking_whisper 같은 수동 전환 플래그를 직접 바꾼다. 모두 Tk 스레드에서 쓰인다(락 없음).
부르는 것: world.GameState·is_typed_monster, packet_monitor_core.MONSTER_TYPE_CANDIDATES.
"""
from enum import Enum
from dataclasses import replace
import time
from packet_monitor_core import MONSTER_TYPE_CANDIDATES
from .world import GameState, is_typed_monster


# 전투 종료로 보는 디코더 kind 묶음(0x308C 종료, 0x32DF 코드 25 종료 알림, 0x0FA4 결과 스냅샷)입니다.
# 셋 중 어느 것이 먼저 오거나 중복으로 와도 같은 종료 처리를 하려고 한 곳에 묶습니다.
BATTLE_END_KINDS = ('battle_end_candidate', 'battle_end_notice_candidate', 'battle_result_snapshot_candidate')
# C2S 0x30DE(전투 불가 알림)의 값을 상단에 표시하는 시간(초)입니다.
# 패킷 하나로 끝나는 신호라 잠깐 보여 주고 지워야 오래된 값으로 오해하지 않습니다(PI_APP_README: 5초).
REJECTION_NOTICE_SECONDS = 5


class Phase(str, Enum):
    """Phase 는 캐릭터 단계 값 묶음이며, 값이 곧 화면 표시 문구입니다.
    판단 코드(Hunter 등)가 문자열 비교 대신 단계 이름으로 분기하도록 Enum 으로 둡니다.
    """

    UNKNOWN = "확인 중"
    OFFLINE = "캡처 중지 / 연결 종료"
    FIELD_READY = "일반 필드 · 전투 가능"
    FIELD_UNCONFIRMED = "일반 필드 · 전투모드 미수신"
    FIELD_BLOCKED = "일반 필드 · 전투 불가"
    WAITING = "전투 대기"
    BATTLE = "전투"


class CharacterState:
    """CharacterState 는 자기 캐릭터의 단계와 전투 주기를 패킷으로 갱신하는 상태 머신입니다.
    GameState 는 시각화와 공유하는 순수 객체 모델이라 자동 입력에 필요한 판단(필드 확정·전투 번호·종료 근거)을 따로 둡니다.
    DecisionRuntime 이 (CharacterState 객체, session, battle_number) 를 전투 키로 쓰므로, 새 캡처는 이 객체를 새로 만듭니다.
    """

    def __init__(self):
        """__init__ 은 빈 월드와 미확인 상태로 시작합니다.
        캡처 직후에는 어떤 패킷도 믿을 근거가 없으므로 필드 확정·전투모드를 모두 미확인(None/False)으로 둡니다.
        """
        self.world = GameState()
        # 본캐 전투모드(0x0619): None 미수신, True/False 켜짐/꺼짐. combat_epoch 는 켜질 때마다 증가한다.
        self.combat = None
        self.combat_epoch = 0
        self.capturing = False
        # 마지막으로 반영한 S2C 패킷의 unix 시각(초). 전투 종료 판정에서 순서가 뒤바뀐 패킷을 거른다.
        self.last_packet = 0
        # 일반 필드에서 내 좌표를 받았다는 확인. 전투 대기·진입에서 False 로 돌아간다.
        self.field_confirmed = False
        # 전투 전 마지막 필드 위치(Entity 복사본). 전투 종료 때 복원한다.
        self.field_position = None
        # 전투 요청/대기부터 종료까지의 한 주기 안에 있는지. 종료 처리를 한 번만 하려고 쓴다.
        self.in_battle_cycle = False
        self.connection_closed = False
        # 추적 중인 게임 TCP 연결 (src, sport, dst, dport). FIN/RST 이벤트와 대조한다.
        self.peer = None
        self.login_step = '접속 확인 중'
        self.rejected = False
        self.rejection_notice = None
        self.rejection_notice_until = 0
        # UI 에서 수동으로 전환하는 플래그(본캐 사망/부활, 귓속말 확인).
        self.dead = False
        self.checking_whisper = False
        self.battle_number = 0
        self.battle_target = None
        self.battle_started_at = None
        self.battle_entered_monotonic = None
        # 영상으로 확정한 전투 배치 패턴 이름. DecisionRuntime 이 채운다.
        self.pattern = None
        # '전투종료' 표시를 유지할 monotonic 시각.
        self.ended_until = 0

    def field_return_signal(self, fields):
        """field_return_signal 은 전투 중 받은 패킷에서 일반 필드 몬스터 객체를 찾아 그 ID 를 돌려줍니다.
        종료/결과 패킷이 빠져도 같은 세션에 필드 몬스터 패킷이 다시 오면 전투가 끝났다고 보려고 존재합니다.
        반환: 16비트 객체 ID 또는 None. 0x8000 비트가 켜진 ID 를 몬스터로 보는 규칙은 관찰에 따른 것으로 보입니다.
        """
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
        """finish_battle 은 전투를 끝내고 일반 필드 상태로 되돌립니다.
        전투 중 객체(전투 맵 좌표)가 필드 판단에 섞이지 않게 엔티티를 비우고, 전투 전 내 필드 좌표를 복원합니다.
        엔티티 정리·'전투종료' 1초 표시는 한 전투 주기에 한 번만 해, 중복 종료 패킷이 새 필드 몬스터를 지우지 않게 합니다.
        """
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
        """apply 는 패킷 레코드 하나를 월드와 캐릭터 상태에 반영하고, 전투 종료로 판정했으면 그 근거를 돌려줍니다.
        월드 반영(GameState.apply) 전후의 상태를 비교해야 전투 진입·세션 변경·종료를 알 수 있어 한 함수에서 순서대로 처리합니다.
        반환: 종료 근거 dict(source·opcode·field_entity) 또는 None. record['unix_s'] 는 패킷 캡처 시각(초)입니다.
        """
        fields = record.get('decoded') or {}
        kind = fields.get('kind')
        # 클라이언트(C2S)의 전투 불가 알림 0x30DE: 부호 없는 32비트 LE 두 값을 잠깐 표시만 한다.
        if (record.get('direction') == 'C2S' and record.get('server_port') == 8000
                and kind == 'battle_rejection_notice_candidate'):
            self.rejection_notice = tuple(fields['values_raw'])
            self.rejection_notice_until = time.monotonic() + REJECTION_NOTICE_SECONDS
            return
        # 필드에서 내가 보낸 전투 시작 요청은 전투 주기의 시작으로 본다(서버 응답 전이라도 대기로 표시).
        if (record.get('direction') == 'C2S' and record.get('server_port') == 8000
                and record.get('session') == self.world.session
                and kind == 'battle_start_request_candidate'
                and self.field_confirmed and not self.world.battle):
            self.world.waiting_since = record['unix_s']
            self.in_battle_cycle = True
            self.ended_until = 0
        # 이하 상태는 게임 서버(8000)가 보낸 패킷으로만 바꾼다.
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
        # 같은 세션의 전투 중, 전투 시작 뒤이고 순서가 뒤바뀌지 않은 패킷에서 필드 몬스터가 보이면 종료로 본다.
        if (was_battle and old_session == record.get('session') and self.battle_started_at is not None
                and record['unix_s'] > self.battle_started_at and record['unix_s'] >= self.last_packet):
            field_entity = self.field_return_signal(fields)
            if field_entity is not None:
                end_evidence = dict(source=kind, opcode=record.get('opcode'), field_entity=field_entity)
                # 첫 필드 패킷을 반영하기 전에 필드 상태를 복원해야
                # 그 패킷의 좌표가 남고 컨테이너 패킷이 객체를 채울 수 있다.
                self.finish_battle()
                w.opponents.clear()
                w.opponent_entries = None
                w.pending_roster.clear()
        if kind in BATTLE_END_KINDS and old_session == record.get('session') and (was_battle or self.in_battle_cycle):
            end_evidence = dict(source=kind, opcode=record.get('opcode'))
            # 결과 패킷이 첫 종료 신호이면서 이미 새 필드 객체를 담고 있을 수 있어, 월드 반영 전에 종료한다.
            self.finish_battle()
        w.apply(record)
        # 월드가 다른 세션의 패킷을 거부했으면(로그인 전환 신호가 아님) 캐릭터 상태도 바꾸지 않는다.
        if w.session != record.get('session'):
            return
        self.last_packet = record['unix_s']
        self.connection_closed = False
        self.peer = tuple(record.get(k) for k in ('src','sport','dst','dport'))
        if old_player != w.player:
            self.combat = None
        # 새 세션·캐릭터 선택·맵 이동은 이전 캐릭터의 전투/필드 판단을 모두 무효로 만든다.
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
        # 서버의 전투 거절(현재는 코드 14 로 확정된 응답): 대기를 풀고 필드로 돌아간 것으로 본다.
        if kind == 'battle_rejection_response':
            self.rejected = True
            w.waiting_since = None
            self.field_confirmed = self.field_position is not None or self.field_confirmed
            self.in_battle_cycle = False
        # 월드가 막 전투로 바뀌었으면 새 전투 주기를 연다.
        if w.battle and not was_battle:
            self.battle_number += 1
            self.battle_target = w.confirmed_battle_target(record['unix_s'])
            self.battle_started_at = record['unix_s']
            # 퇴각 타이머는 캡처 시점(monotonic)부터 센다. 캡처 시각이 없으면 지금으로 대신한다.
            captured_at = record.get('captured_monotonic')
            self.battle_entered_monotonic = time.monotonic() if captured_at is None else captured_at
            self.pattern = None
            self.rejected = False
        # 0x0619 전투모드는 본캐 것만 반영한다. 켜짐으로 바뀔 때 epoch 를 올려 Hunter 가 F 입력 시점을 안다.
        if kind == 'combat_mode' and w.player is not None and fields['entity_id'] & 0xFFFF == w.player:
            if fields['combat'] and self.combat is not True:
                self.combat_epoch += 1
            self.combat = fields['combat']
            if self.combat:
                self.rejected = False
        # 0x0622 전투 대기 신호가 본캐에 오면 전투 대기로 본다.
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
            # 결과 패킷이 더 새로운 필드 위치를 담을 수 있다. 종료/결과 패킷이
            # 중복으로 와도 새로 받은 필드 몬스터를 지우면 안 된다.
            own_detail = next((d for d in fields.get('embedded_entities', []) + fields.get('compact_entities', [])
                               if w.player is not None and d['entity_id'] & 0xFFFF == w.player
                               and 'x_candidate' in d and 'y_candidate' in d), None)
            if own_detail:
                w.position(w.player, own_detail['x_candidate'], own_detail['y_candidate'], record['unix_s'])
        own = w.entities.get(w.player)
        # 이 패킷으로 내 좌표가 갱신됐으면(seen 이 이 패킷 시각) 일반 필드에 있다고 확정한다.
        if kind in ('entity_position_updates', 'entity_detail_candidate', 'entity_container_candidate', 'map_transition_candidate'):
            if own and own.seen == record['unix_s'] and own.x is not None:
                self.field_confirmed = True
        if self.field_confirmed and not w.battle and w.waiting_since is None and own and own.x is not None:
            self.field_position = replace(own)
        return end_evidence

    def phase(self, now=None):
        """phase 는 현재 캐릭터 단계(Phase)를 우선순위대로 판정합니다.
        여러 조건이 겹칠 수 있어(예: 사망이면서 전투) 오프라인 > 사망 > 전투 > 전투 불가 > 대기 > 미확인 > 전투모드 순으로 하나만 고릅니다.
        now 인자는 계산만 하고 쓰이지 않습니다.
        """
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
        """blocked_reason 은 전투를 시작하면 안 되는 사유를 문구로 돌려줍니다(없으면 빈 문자열).
        사망·포만감 0·전투 거부는 자동 우클릭을 멈춰야 하는 조건이라 phase 와 화면 표시가 같은 문구를 쓰게 한 곳에 둡니다.
        """
        if self.dead:
            return '본캐릭터 사망'
        if self.world.satiety == 0:
            return '포만감 0'
        if self.rejected:
            return '전투 거부 패킷'
        return ''

    def rejection_notice_tag(self):
        """rejection_notice_tag 는 최근 5초 안에 받은 0x30DE 값을 `[전투 거부(a,b)]` 로 돌려줍니다.
        캡처가 멈추거나 연결이 끊긴 뒤에는 오래된 값이 남아 보이지 않게 빈 문자열을 돌려줍니다.
        """
        if (self.capturing and not self.connection_closed and self.rejection_notice is not None
                and time.monotonic() < self.rejection_notice_until):
            first, second = self.rejection_notice
            return f'[전투 거부({first},{second})]'
        return ''

    def display(self, video_detail=''):
        """display 는 상단에 보일 (단계 문구, 세부 사유)를 만듭니다.
        Phase 보다 사용자 단계 구분이 세밀하고(패턴 읽기·전투종료·귓속말 확인), DecisionRuntime 이 이 단계 문구로 영상 FPS 를 정하므로 문구를 바꾸면 그쪽도 맞춰야 합니다.
        video_detail: 영상 판독 상태 문구('거상 창 없음' 등).
        """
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
