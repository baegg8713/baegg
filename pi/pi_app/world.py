"""Shared packet-derived world model; no UI or hardware dependency."""
from dataclasses import dataclass
from packet_monitor_core import MONSTER_TYPE_CANDIDATES


def is_monster(entity):
    return entity.type_code not in (0x42, 0x43)


def is_typed_monster(entity):
    """Known monster codes used when interpreting paired battle packets."""
    return entity.type_code in MONSTER_TYPE_CANDIDATES

MONSTER_COLORS = ("#f37777", "#b891ff", "#fb9f53", "#63b7ef", "#f18ac7", "#63d5d9", "#ef5966", "#8e9cff")
FIELD_TYPE_MEMORY_SECONDS = 30

@dataclass
class Entity:
    x: int | None = None
    y: int | None = None
    seen: float = 0
    type_code: int | None = None
    subtype: int | None = None
    name: str = ""
    moved_at: float | None = None


class GameState:
    def __init__(self):
        self.session = None
        self.server_ip = ""
        self.player = None
        self.map_name = ""
        self.clock = None
        self.reset_character()

    def reset_character(self):
        self.player = None
        self.map_name = ""
        self.entities = {}
        self.field_monster_types = {}
        self.monster_colors = {}
        self.battle = False
        self.waiting_since = None
        self.awaiting_result = False
        self.marker = None
        self.allies = []
        self.opponents = {}
        self.opponent_entries = None
        self.wait_signals = {}
        self.paired_wait_signals = {}
        self.engagements = {}
        self.pending_wait_actor = None
        self.pending_roster = []
        self.roster_time = 0
        self.satiety = None
        self.satiety_before = None
        self.satiety_after = None
        self.last_experience = None
        self.last_gains = []

    def position(self, ident, x, y, stamp):
        ident &= 0xFFFF
        entity = self.entities.setdefault(ident, Entity())
        if stamp < entity.seen:
            return entity
        if entity.type_code is None and not self.battle:
            known = self.field_monster_types.get(ident)
            if known and 0 <= stamp - known[2] <= FIELD_TYPE_MEMORY_SECONDS:
                entity.type_code, entity.subtype = known[:2]
        moved = entity.x is not None and entity.y is not None and (entity.x,entity.y) != (x,y)
        if moved:
            entity.moved_at = stamp
            engaged = self.engagements.get(ident)
            if engaged and stamp-engaged['stamp'] > engaged['hold_s']:
                # No decoded end event for other players: resume only after a
                # fresh real movement beyond the observed signal hold window.
                self.engagements.pop(ident,None)
        entity.x, entity.y, entity.seen = x, y, stamp
        return entity

    def describe(self, detail, stamp):
        ident = detail['entity_id'] & 0xFFFF
        entity = self.position(ident, detail['x_candidate'], detail['y_candidate'], stamp)
        if stamp < entity.seen:
            return
        code = detail['type_raw']
        subtype = detail.get('subtype_raw')
        if subtype is not None or entity.type_code != code:
            entity.subtype = subtype
        entity.type_code = code
        if not self.battle:
            if is_typed_monster(entity) and subtype is not None:
                self.field_monster_types[ident] = (code, subtype, stamp)
            elif not is_typed_monster(entity) or entity.subtype is None:
                self.field_monster_types.pop(ident, None)

    def confirmed_battle_target(self, stamp):
        """Resolve a single monster paired with this player immediately before entry."""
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
        fields = record.get("decoded", {})
        kind = fields.get("kind")
        if record.get("direction") != "S2C" or record.get("server_port") != 8000 or not kind:
            return
        stamp = record["unix_s"]
        session = record["session"]
        if self.session != session:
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
            if self.player is not None and self.player != fields["entity_id"]:
                self.field_monster_types.clear()
            self.player = fields["entity_id"]
        elif kind == "map_transition_candidate":
            self.entities.clear()
            self.field_monster_types.clear()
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
            self.entities.setdefault(ident, Entity()).name = fields["name_cp949"]
            if self.player is None and "player_id_by_name" in fields:
                self.player = fields["player_id_by_name"]
        elif kind == "entity_update_candidate":
            ident = fields["entity_id"] & 0xFFFF
            self.field_monster_types.pop(ident, None)
            entity = self.entities.get(ident)
            if entity:
                entity.x = entity.y = None
                entity.moved_at = None
                if is_typed_monster(entity):
                    # The server can reuse the ID for an object of another subtype.
                    entity.type_code = entity.subtype = None
            self.wait_signals.pop(ident, None)
            self.paired_wait_signals.pop(ident, None)
            self.engagements.pop(ident,None)
        elif kind == "entity_id_candidate" and fields["id_u32"] >> 16 == 1:
            # The field sends player ID, then monster ID in the same short burst.
            ident = fields["id_low16"]
            entity = self.entities.get(ident)
            if ident == self.player or (entity is not None and entity.type_code in (0x42,0x43)) or (0 < ident < 0x8000 and
                    (entity is None or entity.type_code in (None, 0x42, 0x43))):
                self.pending_wait_actor = (ident, stamp)
            elif (ident & 0x8000 or (entity is not None and is_typed_monster(entity))) and self.pending_wait_actor:
                actor, seen = self.pending_wait_actor
                self.pending_wait_actor = None
                if actor != ident and 0 <= stamp - seen <= 0.020:
                    self.paired_wait_signals[ident] = stamp
                    self.engagements[ident] = dict(actor=actor,stamp=stamp,hold_s=11)
        elif kind == "battle_wait_signal_candidate":
            ident = fields["entity_id"] & 0xFFFF
            self.wait_signals[ident] = stamp
            previous = self.engagements.get(ident,{})
            self.engagements[ident] = dict(actor=previous.get('actor'),stamp=stamp,
                                          hold_s=max(2,previous.get('hold_s',2)))
        elif kind == "battle_roster_candidate":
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
        if not self.battle and kind in ("map_transition_candidate", "entity_container_candidate"):
            details = fields.get("embedded_entities", []) + fields.get("compact_entities", [])
            for detail in details:
                self.describe(detail, stamp)
        elif kind == "battle_result_snapshot_candidate" and self.player is not None:
            embedded = fields.get("embedded_entities", [])
            own = next((entry for entry in embedded
                        if entry["entity_id"] & 0xFFFF == self.player), None)
            if own:
                for detail in embedded + fields.get("compact_entities", []):
                    if (detail["entity_id"] >> 16 == own["entity_id"] >> 16
                            and detail.get("type_raw") in MONSTER_TYPE_CANDIDATES):
                        self.describe(detail, stamp)

    def monster_color(self, code):
        if code not in self.monster_colors:
            self.monster_colors[code] = MONSTER_COLORS[len(self.monster_colors) % len(MONSTER_COLORS)]
        return self.monster_colors[code]

