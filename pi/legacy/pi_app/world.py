"""패킷에서 만든 공유 월드 모델입니다. UI·하드웨어에 의존하지 않습니다.

계층: 해석·판단(상태 저장). 서버(TCP 8000)가 보낸 S2C 디코딩 레코드로 세션·본캐 ID·맵·엔티티 좌표/유형,
전투 대기·진입·종료 신호, 다른 유저와 몬스터의 교전 신호, 포만감·경험치를 갱신한다.
호출자: state.CharacterState(apply·position·confirmed_battle_target), targeting(battle_exclusion_reason),
hunting·decision(is_monster·is_typed_monster). 문서(PI_APP_README)상 기존 시각화 앱과 공유하는 모델이다.
부르는 것: packet_monitor_core.MONSTER_TYPE_CANDIDATES 만. 좌표는 게임 좌표(정수)이고 시각 stamp 는 패킷 캡처 unix 초다.
"""
from dataclasses import dataclass
from baegg.pi.packet_monitor_core import MONSTER_TYPE_CANDIDATES


def is_monster(entity):
    """is_monster 는 유형 코드가 0x42·0x43 이 아닌 객체를 몬스터로 봅니다.
    0x42·0x43 은 유저(캐릭터) 쪽 코드로 쓰이므로(entity_id_candidate 처리와 같은 규칙) 나머지를 몬스터 후보로 둡니다.
    유형 미수신(None)도 몬스터로 분류된다는 점에 유의합니다.
    """
    return entity.type_code not in (0x42, 0x43)


def is_typed_monster(entity):
    """is_typed_monster 는 유형 코드가 알려진 몬스터 코드(MONSTER_TYPE_CANDIDATES)인지 봅니다.
    짝지은 전투 신호를 해석하거나 자동 클릭 대상을 고를 때 유형이 확인된 몬스터만 믿으려고 is_monster 와 따로 둡니다.
    """
    return entity.type_code in MONSTER_TYPE_CANDIDATES

# 몬스터 유형 코드별로 돌려 쓰는 표시 색 목록(#RRGGBB)입니다.
# 시각화에서 같은 유형을 같은 색으로 보이게 하려고 유형이 처음 나온 순서대로 배정합니다.
MONSTER_COLORS = ("#f37777", "#b891ff", "#fb9f53", "#63b7ef", "#f18ac7", "#63d5d9", "#ef5966", "#8e9cff")
# 필드에서 확인한 몬스터 유형을 ID 별로 기억하는 시간(초)입니다.
# 전투에서 돌아온 뒤 위치 패킷만 받은 몬스터의 유형을 복원하되, 오래되면 서버가 ID 를 재사용했을 수 있어 버립니다.
# 30초에서 120초로 늘렸다: 전투(최대 16초)·퇴각·결과 표시가 30초를 넘으면 돌아온 몬스터가 모두 유형 미분류로 남았다.
# ID 재사용은 0x03FA 객체 갱신이 기억을 지우므로 시간을 늘려도 안전하다.
FIELD_TYPE_MEMORY_SECONDS = 120

@dataclass
class Entity:
    """Entity 는 객체 하나의 마지막 좌표·수신 시각·유형입니다.
    패킷마다 일부 필드만 오므로(위치만, 유형만) 모두 비어 있을 수 있게 기본값을 둡니다.
    x,y: 게임 좌표, seen: 마지막 좌표 수신 unix 초, moved_at: 좌표가 실제로 바뀐 마지막 시각.
    """

    x: int | None = None
    y: int | None = None
    seen: float = 0
    type_code: int | None = None
    subtype: int | None = None
    name: str = ""
    moved_at: float | None = None


class GameState:
    """GameState 는 한 게임 세션의 객체·전투 신호를 담는 월드 모델입니다.
    판단(자동 입력)과 표시(시각화)가 같은 해석 결과를 쓰게 하려고 UI·하드웨어와 분리해 둡니다.
    세션이 바뀌면 캐릭터 단위 상태를 모두 초기화합니다.
    """

    def __init__(self):
        """__init__ 은 세션 없는 빈 월드를 만듭니다.
        세션·서버 IP 는 캐릭터 초기화(reset_character)로 지우지 않는 값이라 여기서만 정합니다.
        """
        self.session = None
        self.server_ip = ""
        self.player = None
        self.map_name = ""
        self.clock = None
        self.reset_character()

    def reset_character(self):
        """reset_character 는 캐릭터·맵에 딸린 모든 상태를 비웁니다.
        캐릭터 선택이나 새 세션 뒤에 이전 캐릭터의 객체·전투 신호가 남으면 엉뚱한 대상을 판단하므로 통째로 초기화합니다.
        """
        self.player = None
        self.map_name = ""
        self.entities = {}
        # ID → (type_code, subtype, 확인 시각). 필드 몬스터 유형 기억(FIELD_TYPE_MEMORY_SECONDS).
        self.field_monster_types = {}
        # 이름 → (type_code, subtype). 같은 맵에서 이름으로 확인한 몬스터 유형(맵 이동·캐릭터 변경 때 비운다).
        # 상세 패킷 없이 위치·이름만 받은 몬스터에 같은 이름 몬스터의 유형을 붙이려는 것이다.
        self.field_monster_names = {}
        self.monster_colors = {}
        self.battle = False
        self.waiting_since = None
        # 전투 진입 뒤 결과 스냅샷을 아직 받지 않았는지. 결과의 경험치·포만감을 이 전투에 귀속시킨다.
        self.awaiting_result = False
        self.marker = None
        self.allies = []
        # 상대 유형 코드 → 마지막으로 본 시각.
        self.opponents = {}
        self.opponent_entries = None
        # ID → 마지막 직접 전투 대기 신호(0x0622) 시각.
        self.wait_signals = {}
        # 몬스터 ID → 유저-몬스터 연속 ID 신호를 본 시각.
        self.paired_wait_signals = {}
        # 몬스터 ID → dict(actor=교전 유저 ID 또는 None, stamp=신호 시각, hold_s=유지 초).
        self.engagements = {}
        # 연속 ID 신호의 앞쪽(유저) ID 와 시각. 바로 뒤 몬스터 ID 와 짝짓는다.
        self.pending_wait_actor = None
        self.pending_roster = []
        self.roster_time = 0
        self.satiety = None
        self.satiety_before = None
        self.satiety_after = None
        self.last_experience = None
        self.last_gains = []

    def position(self, ident, x, y, stamp):
        """position 은 객체의 게임 좌표를 갱신하고 실제 이동 여부를 기록합니다.
        재조립 순서상 더 오래된 패킷이 늦게 올 수 있어 seen 보다 이른 stamp 는 무시하고,
        "최근에 실제로 움직인 몬스터"만 클릭하는 규칙을 위해 좌표가 바뀐 때만 moved_at 을 바꿉니다.
        ident: 하위 16비트만 쓴다. 반환: 해당 Entity.
        """
        ident &= 0xFFFF
        entity = self.entities.setdefault(ident, Entity())
        if stamp < entity.seen:
            return entity
        # 전투에서 돌아와 위치만 받은 객체는 30초 안에 같은 ID 로 확인한 유형을 복원한다.
        if entity.type_code is None and not self.battle:
            known = self.field_monster_types.get(ident)
            if known and 0 <= stamp - known[2] <= FIELD_TYPE_MEMORY_SECONDS:
                entity.type_code, entity.subtype = known[:2]
        self.learn_name(entity)
        # 최초 출현(좌표 없음)이나 같은 좌표 재수신은 이동이 아니다.
        moved = entity.x is not None and entity.y is not None and (entity.x,entity.y) != (x,y)
        if moved:
            entity.moved_at = stamp
            engaged = self.engagements.get(ident)
            if engaged and stamp-engaged['stamp'] > engaged['hold_s']:
                # 다른 유저의 전투 종료는 해독된 이벤트가 없다. 관찰한 신호 유지 시간을
                # 넘긴 뒤의 새 실제 이동이 있을 때만 교전 배제를 푼다.
                self.engagements.pop(ident,None)
        entity.x, entity.y, entity.seen = x, y, stamp
        return entity

    def describe(self, detail, stamp):
        """describe 는 객체 상세(좌표+유형) 한 건을 반영하고 필드 몬스터 유형 기억을 갱신합니다.
        위치 패킷에는 유형이 없으므로 상세 패킷에서 확인한 유형을 ID 별로 기억해 두어야 나중에 복원할 수 있습니다.
        detail: entity_id·x_candidate·y_candidate·type_raw·(subtype_raw) 를 가진 dict.
        """
        ident = detail['entity_id'] & 0xFFFF
        entity = self.position(ident, detail['x_candidate'], detail['y_candidate'], stamp)
        # position 이 오래된 패킷이라 무시했으면 유형도 덮어쓰지 않는다.
        if stamp < entity.seen:
            return
        code = detail['type_raw']
        subtype = detail.get('subtype_raw')
        # 하위 유형이 없는 상세는 같은 유형일 때 기존 하위 유형을 유지한다.
        if subtype is not None or entity.type_code != code:
            entity.subtype = subtype
        entity.type_code = code
        if not self.battle:
            if is_typed_monster(entity) and subtype is not None:
                self.field_monster_types[ident] = (code, subtype, stamp)
            elif not is_typed_monster(entity) or entity.subtype is None:
                self.field_monster_types.pop(ident, None)
        self.learn_name(entity)

    def learn_name(self, entity):
        """learn_name 은 이름과 유형을 서로 맞춥니다: 유형을 아는 몬스터면 이름별 유형을 기억하고, 유형을 모르면 기억에서 채웁니다.
        위치 패킷에는 유형이 없어, 상세 패킷을 놓친 몬스터도 같은 이름의 몬스터 유형으로 분류하려는 것이다. 전투 중에는 하지 않는다.
        """
        if self.battle or not entity.name:
            return
        if is_typed_monster(entity) and entity.subtype is not None:
            self.field_monster_names[entity.name] = (entity.type_code, entity.subtype)
        elif entity.type_code is None and entity.name in self.field_monster_names:
            entity.type_code, entity.subtype = self.field_monster_names[entity.name]

    def confirmed_battle_target(self, stamp):
        """confirmed_battle_target 은 전투 진입 직전 본캐와 짝지어진 몬스터가 정확히 하나면 그 (ID, (유형, 하위 유형))을 돌려줍니다.
        수동으로 전투를 시작해도 최근 전투 상대 유형을 자동 우클릭 기준으로 삼으려고 존재하며, 후보가 여럿이면 잘못 고를 수 있어 None 을 돌려줍니다.
        짝 신호 유효 시간은 11초(연속 신호 유지 구간과 같다)입니다.
        """
        if self.player is None:
            return None
        candidates = [ident for ident, paired_at in self.paired_wait_signals.items()
                      if 0 <= stamp - paired_at <= 11
                      and self.engagements.get(ident, {}).get('actor') == self.player]
        if len(candidates) != 1:
            return None
        ident = candidates[0]
        entity = self.entities.get(ident)
        if entity and entity.subtype is not None and is_typed_monster(entity):
            return ident, (entity.type_code, entity.subtype)
        return None

    def battle_exclusion_reason(self, ident, now):
        """battle_exclusion_reason 은 다른 전투에 묶인 것으로 보이는 몬스터의 클릭 제외 사유를 돌려줍니다(없으면 None).
        다른 전투에 묶인 몬스터를 누르면 전투로 이어지지 않는 것으로 보여, 교전·직접 대기(2초)·연속 신호(11초) 중 하나라도 있으면 뺍니다.
        now: unix 초(패킷 시각과 같은 기준).
        """
        engaged = self.engagements.get(ident)
        if engaged:
            actor = engaged.get('actor')
            owner = '다른 유저' if actor is not None and actor != self.player else '자기 캐릭터' if actor is not None else '상대 미확인'
            return f'{owner} 전투/대기 신호 · 클릭 제외'
        direct = self.wait_signals.get(ident)
        paired = self.paired_wait_signals.get(ident)
        if direct is not None and 0 <= now-direct <= 2:
            return '직접 전투 대기 신호 · 클릭 제외'
        if paired is not None and 0 <= now-paired <= 11:
            return '유저-몬스터 연속 신호 · 클릭 제외'
        return None

    def apply(self, record):
        """apply 는 S2C(서버 포트 8000) 디코딩 레코드 하나를 월드에 반영합니다.
        세션이 바뀐 직후 이전 연결의 늦은 패킷이 새 캐릭터 상태를 오염시키지 않도록, 로그인·캐릭터 전환 신호로만 새 세션을 받아들입니다.
        kind 별 opcode 는 packet_monitor_core 의 디코더가 정한다(예: 0x03FA entity_update, 0x0622 전투 대기, 0x044D 로스터, 0x044E 참가자).
        """
        fields = record.get("decoded", {})
        kind = fields.get("kind")
        if record.get("direction") != "S2C" or record.get("server_port") != 8000 or not kind:
            return
        stamp = record["unix_s"]
        session = record["session"]
        if self.session != session:
            # 이미 세션이 있으면 접속 전환 신호가 아닌 다른 세션 패킷은 버린다.
            if self.session is not None and kind not in (
                    "secondary_login_screen_candidate", "character_selection_candidate",
                    "game_entry_candidate", "player_id_candidate"):
                return
            self.reset_character()
            self.session = session
            self.server_ip = record.get("src", "")
        self.clock = max(self.clock or stamp, stamp)

        if kind == "character_selection_candidate":
            self.reset_character()
        elif kind == "player_id_candidate":
            # 본캐가 바뀌면 이전 캐릭터 기준의 유형 기억을 버린다.
            if self.player is not None and self.player != fields["entity_id"]:
                self.field_monster_types.clear()
                self.field_monster_names.clear()
            self.player = fields["entity_id"]
        elif kind == "map_transition_candidate":
            # 맵 이동은 객체 ID 공간이 바뀌므로 객체·신호·전투 상태를 모두 비운다.
            self.entities.clear()
            self.field_monster_types.clear()
            self.field_monster_names.clear()
            self.battle = False
            self.waiting_since = None
            self.awaiting_result = False
            self.opponents.clear()
            self.opponent_entries = None
            self.wait_signals.clear()
            self.paired_wait_signals.clear()
            self.engagements.clear()
            self.pending_wait_actor = None
            self.pending_roster.clear()
            self.map_name = fields.get("map_name_candidate", "")
            if self.player is not None and fields.get("entry_entity_id", -1) & 0xFFFF == self.player:
                self.position(self.player, fields["x_candidate"], fields["y_candidate"], stamp)
        elif kind == "entity_position_updates":
            for update in fields["updates"]:
                self.position(update["entity_id"], update["x_candidate"], update["y_candidate"], stamp)
        elif kind == "entity_detail_candidate":
            self.describe(fields, stamp)
        elif kind == "entity_name_or_metadata":
            ident = fields["id_u32_candidate"] & 0xFFFF
            named = self.entities.setdefault(ident, Entity())
            named.name = fields["name_cp949"]
            self.learn_name(named)
            if self.player is None and "player_id_by_name" in fields:
                self.player = fields["player_id_by_name"]
        elif kind == "entity_update_candidate":
            # 0x03FA 객체 갱신: 좌표를 무효화하고 그 ID 에 걸린 유형 기억·전투 신호를 모두 지운다.
            ident = fields["entity_id"] & 0xFFFF
            self.field_monster_types.pop(ident, None)
            entity = self.entities.get(ident)
            if entity:
                entity.x = entity.y = None
                entity.moved_at = None
                if is_typed_monster(entity):
                    # 서버가 같은 ID 를 다른 하위 유형의 객체에 재사용할 수 있다. 이름도 옛 객체 것이라 지운다
                    # (남겨 두면 이름 기억이 새 객체에 옛 유형을 붙인다).
                    entity.type_code = entity.subtype = None
                    entity.name = ""
            self.wait_signals.pop(ident, None)
            self.paired_wait_signals.pop(ident, None)
            self.engagements.pop(ident,None)
        elif kind == "entity_id_candidate" and fields["id_u32"] >> 16 == 1:
            # 필드는 짧은 묶음 안에서 유저 ID, 이어서 몬스터 ID 를 보낸다.
            # 상위 16비트 1 인 ID 패킷만 이 신호로 본다. 유저 쪽(본캐, 0x42·0x43, 0x8000 미만 미분류 ID)이면 앞쪽으로 기억한다.
            ident = fields["id_low16"]
            entity = self.entities.get(ident)
            if ident == self.player or (entity is not None and entity.type_code in (0x42,0x43)) or (0 < ident < 0x8000 and
                    (entity is None or entity.type_code in (None, 0x42, 0x43))):
                self.pending_wait_actor = (ident, stamp)
            elif (ident & 0x8000 or (entity is not None and is_typed_monster(entity))) and self.pending_wait_actor:
                # 몬스터 ID 가 유저 ID 뒤 20ms 안에 오면 그 유저와 교전을 시작한 것으로 보고 11초 유지한다.
                actor, seen = self.pending_wait_actor
                self.pending_wait_actor = None
                if actor != ident and 0 <= stamp - seen <= 0.020:
                    self.paired_wait_signals[ident] = stamp
                    self.engagements[ident] = dict(actor=actor,stamp=stamp,hold_s=11)
        elif kind == "battle_wait_signal_candidate":
            # 0x0622 직접 전투 대기 신호: 최소 2초 교전으로 기록하되 이미 아는 교전 유저와 더 긴 유지 시간은 보존한다.
            ident = fields["entity_id"] & 0xFFFF
            self.wait_signals[ident] = stamp
            previous = self.engagements.get(ident,{})
            self.engagements[ident] = dict(actor=previous.get('actor'),stamp=stamp,
                                          hold_s=max(2,previous.get('hold_s',2)))
        elif kind == "battle_roster_candidate":
            # 0x044D 본캐의 로스터(0 이 아닌 유형 코드)는 전투 대기 시작으로 본다. 진입 패킷에 아군이 없을 때 쓴다.
            if not self.battle and (self.player is None or fields["entity_id"] & 0xFFFF == self.player):
                self.pending_roster = [code for code in fields["types_raw"] if code]
                self.roster_time = stamp
                self.waiting_since = stamp
                self.opponents.clear()
                self.opponent_entries = None
        elif kind == "battle_participants_candidate":
            if self.waiting_since is not None or self.battle:
                self.opponent_entries = len(fields["types_raw"])
                for code in fields["types_raw"]:
                    self.opponents[code] = stamp
        elif kind == "battle_entry_candidate":
            self.battle = True
            self.waiting_since = None
            self.awaiting_result = True
            self.marker = fields["battle_marker"]
            self.allies = [code for code in fields.get("types_raw", []) if code]
            # 진입 패킷에 아군 목록이 없으면 15초 안의 로스터로 대신하고, 15초 넘은 상대 정보는 버린다.
            if not self.allies and stamp - self.roster_time <= 15:
                self.allies = self.pending_roster.copy()
            self.opponents = {code: seen for code, seen in self.opponents.items() if stamp - seen <= 15}
            self.satiety_before = self.satiety
            self.satiety_after = None
        elif kind in ("battle_end_candidate", "battle_end_notice_candidate"):
            self.battle = False
            self.waiting_since = None
        elif kind == "satiety_candidate":
            self.satiety = fields["current"]
            if self.awaiting_result:
                self.satiety_after = self.satiety
        elif kind == "battle_result_snapshot_candidate":
            if self.awaiting_result:
                self.last_experience = fields.get("experience_total")
                self.last_gains = list(zip(fields.get("experience_slots", []),
                                          fields.get("experience_gains", [])))
            self.battle = False
            self.awaiting_result = False
            self.waiting_since = None
            self.opponents.clear()
            self.opponent_entries = None
            self.pending_roster.clear()
        # 필드에서 맵 이동·객체 컨테이너 패킷에 담긴 객체 상세를 모두 반영한다(전투 중 컨테이너는 전투 맵 객체라 건너뛴다).
        if not self.battle and kind in ("map_transition_candidate", "entity_container_candidate"):
            details = fields.get("embedded_entities", []) + fields.get("compact_entities", [])
            for detail in details:
                self.describe(detail, stamp)
        elif kind == "battle_result_snapshot_candidate" and self.player is not None:
            # 결과 스냅샷은 본캐와 entity_id 상위 16비트가 같은 알려진 몬스터 유형만 반영한다(같은 맵 묶음으로 보인다).
            embedded = fields.get("embedded_entities", [])
            own = next((entry for entry in embedded
                        if entry["entity_id"] & 0xFFFF == self.player), None)
            if own:
                for detail in embedded + fields.get("compact_entities", []):
                    if (detail["entity_id"] >> 16 == own["entity_id"] >> 16
                            and detail.get("type_raw") in MONSTER_TYPE_CANDIDATES):
                        self.describe(detail, stamp)

    def monster_color(self, code):
        """monster_color 는 유형 코드에 표시 색을 처음 나온 순서대로 배정해 돌려줍니다.
        같은 유형이 화면마다 다른 색으로 보이지 않게 월드(세션) 안에서 배정을 기억합니다. 이 패키지 안에서는 쓰지 않고 시각화용으로 보입니다.
        """
        if code not in self.monster_colors:
            self.monster_colors[code] = MONSTER_COLORS[len(self.monster_colors) % len(MONSTER_COLORS)]
        return self.monster_colors[code]

