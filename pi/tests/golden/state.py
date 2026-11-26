"""상태 계층 차분 테스트의 기대값을 Python 원본(CharacterState)으로 만듭니다.

무작위지만 현실적인 레코드 열(kind 분포·세션 전환·전투 진입/종료·맵 이동·0x03FA·교전 짝 신호·수동 플래그)을
CharacterState.apply 에 넣고, 매 입력 뒤의 상태 요약을 JSONL 로 남긴다. C++ 테스트(tests/state/test_golden.cpp)가
같은 열을 PacketEvent 로 바꿔 StateModel 에 넣고 요약을 비교한다.

실행: cd pi/legacy && PYTHONPATH=/tmp/shim:. python3 ../tests/golden/state.py [seed] [count]
출력: pi/tests/data/state/golden.jsonl
"""
import json
import random
import sys
from pathlib import Path
from unittest.mock import patch

from pi_app.state import CharacterState

OUT = Path(__file__).resolve().parent.parent / 'data' / 'state' / 'golden.jsonl'

PLAYERS = [1, 2, 3]
USERS = [4, 5, 6, 7]
MONSTERS = [0x8001 + i for i in range(10)] + [0x0101, 0x0102]
ALL_IDS = PLAYERS + USERS + MONSTERS
MONSTER_TYPES = [0x44, 0x48, 0x49, 0x4A, 0x4D]
TYPES = MONSTER_TYPES + [0x42, 0x43, 0x99]


class Generator:
    def __init__(self, seed):
        self.r = random.Random(seed)
        self.session = 1
        self.old_sessions = []
        self.stamp = 1000.0
        self.mono = 50.0
        self.player = 1
        self.map_index = 5
        self.mode = 'field'

    def eid(self, ident, other_map=False):
        index = self.map_index if not other_map else self.map_index + 1
        return (index << 16) | ident

    def coord(self):
        return self.r.randint(10, 13), self.r.randint(10, 12)

    def ref(self, ident=None, monster=True, subtype=True):
        r = self.r
        ident = ident if ident is not None else r.choice(MONSTERS if monster else ALL_IDS)
        x, y = self.coord()
        entry = dict(entity_id=self.eid(ident, other_map=r.random() < 0.1), x_candidate=x, y_candidate=y,
                     type_raw=r.choice(MONSTER_TYPES if monster else TYPES))
        if subtype or r.random() < 0.5:
            entry['subtype_raw'] = r.randint(0, 3)
        return entry

    def refs(self, count, include_player=False):
        items = [self.ref() for _ in range(count)]
        if include_player:
            x, y = self.coord()
            items.insert(self.r.randint(0, len(items)),
                         dict(entity_id=self.eid(self.player), x_candidate=x, y_candidate=y, type_raw=0x42,
                              subtype_raw=0))
        return items

    def pick_id(self):
        r = self.r.random()
        if r < 0.25:
            return self.player
        if r < 0.45:
            return self.r.choice(USERS)
        return self.r.choice(MONSTERS)

    def decoded(self):
        r = self.r
        battle = self.mode == 'battle'
        table = [
            ('entity_position_updates', 30), ('entity_detail_candidate', 8), ('entity_container_candidate', 4),
            ('entity_update_candidate', 3), ('entity_id_pair', 7), ('battle_wait_signal_candidate', 4),
            ('battle_roster_candidate', 2), ('battle_participants_candidate', 2),
            ('battle_entry_candidate', 3 if not battle else 1), ('battle_end_candidate', 2 if battle else 0.5),
            ('battle_end_notice_candidate', 1), ('battle_result_snapshot_candidate', 2 if battle else 0.5),
            ('satiety_candidate', 3), ('combat_mode', 4), ('map_transition_candidate', 0.8),
            ('character_selection_candidate', 0.3), ('player_id_candidate', 1), ('entity_name_or_metadata', 2),
            ('battle_rejection_response', 1), ('secondary_login_screen_candidate', 0.3),
            ('secondary_login_transition_candidate', 0.3), ('game_entry_candidate', 0.3),
            ('battle_start_request_candidate', 3), ('battle_rejection_notice_candidate', 1),
            ('client_movement_candidate', 2), ('unknown', 3), ('chat_candidate', 1),
        ]
        kinds, weights = zip(*table)
        kind = r.choices(kinds, weights)[0]
        if kind == 'entity_position_updates':
            ids = [self.pick_id() for _ in range(r.randint(1, 3))]
            updates = []
            for ident in ids:
                x, y = self.coord()
                updates.append(dict(entity_id=self.eid(ident), x_candidate=x, y_candidate=y, extra_byte=0))
            return dict(kind=kind, count=len(updates), updates=updates)
        if kind == 'entity_detail_candidate':
            return dict(kind=kind, **self.ref(self.pick_id(), monster=r.random() < 0.7, subtype=r.random() < 0.7))
        if kind == 'entity_container_candidate':
            d = dict(kind=kind, entity_count_candidate=1)
            if r.random() < 0.6:
                d['embedded_entities'] = self.refs(r.randint(1, 3), include_player=r.random() < 0.4)
            if r.random() < 0.5:
                d['compact_entities'] = self.refs(r.randint(1, 3))
            return d
        if kind == 'entity_update_candidate':
            return dict(kind=kind, entity_id=self.pick_id(), value_raw=0)
        if kind == 'entity_id_pair':
            return 'pair'
        if kind == 'battle_wait_signal_candidate':
            return dict(kind=kind, entity_id=self.pick_id(), detail_raw=0)
        if kind == 'battle_roster_candidate':
            ident = self.player if r.random() < 0.7 else r.choice(USERS)
            types = [r.choice([0, 0, 0x42, 0x44]) for _ in range(12)]
            return dict(kind=kind, entity_id=ident, types_raw=types, tail_raw=0)
        if kind == 'battle_participants_candidate':
            return dict(kind=kind, types_raw=[r.choice(MONSTER_TYPES + [0x10, 0x20]) for _ in range(r.randint(1, 4))])
        if kind == 'battle_entry_candidate':
            d = dict(kind=kind, battle_marker=r.randint(1, 9), snapshot_bytes=6065)
            if r.random() < 0.5:
                d['types_raw'] = [r.choice([0, 0x42, 0x43]) for _ in range(12)]
            self.mode = 'battle'
            return d
        if kind in ('battle_end_candidate', 'battle_end_notice_candidate'):
            d = dict(kind=kind)
            if r.random() < 0.3:
                d['embedded_entities'] = self.refs(r.randint(0, 2), include_player=r.random() < 0.7)
            self.mode = 'field'
            return d
        if kind == 'battle_result_snapshot_candidate':
            d = dict(kind=kind, roster_slots_candidate=10)
            if r.random() < 0.6:
                d['experience_total'] = r.randint(0, 10 ** 9)
                slots = sorted(r.sample(range(1, 13), r.randint(0, 3)))
                d['experience_slots'] = slots
                d['experience_gains'] = [r.randint(0, 50000) for _ in slots]
            if r.random() < 0.6:
                d['embedded_entities'] = self.refs(r.randint(0, 3), include_player=r.random() < 0.7)
                if r.random() < 0.5:
                    d['compact_entities'] = self.refs(r.randint(1, 3))
            self.mode = 'field'
            return d
        if kind == 'satiety_candidate':
            return dict(kind=kind, current=0 if r.random() < 0.04 else r.randint(0, 4000))
        if kind == 'combat_mode':
            ident = self.player if r.random() < 0.75 else r.choice(USERS)
            return dict(kind=kind, entity_id=ident, combat=r.random() < 0.85)
        if kind == 'map_transition_candidate':
            x, y = self.coord()
            if r.random() < 0.5:
                self.map_index = r.choice([5, 6, 9])
            d = dict(kind=kind, map_index_candidate=self.map_index, map_name_candidate=r.choice(['한양', '부산', '동굴']),
                     x_candidate=x, y_candidate=y)
            if r.random() < 0.7:
                d['entry_entity_id'] = self.eid(self.player)
            if r.random() < 0.4:
                d['embedded_entities'] = self.refs(r.randint(1, 2), include_player=r.random() < 0.5)
            self.mode = 'field'
            return d
        if kind == 'player_id_candidate':
            if r.random() < 0.3:
                self.player = r.choice(PLAYERS)
            return dict(kind=kind, entity_id=self.player)
        if kind == 'entity_name_or_metadata':
            ident = self.pick_id()
            d = dict(kind=kind, id_u32_candidate=self.eid(ident), id_low16=ident, name_cp949=r.choice(['가', '나다', 'abc']))
            if r.random() < 0.3:
                d['player_id_by_name'] = r.choice(PLAYERS)
            return d
        if kind == 'battle_rejection_response':
            return dict(kind=kind, code_raw=14, battle_state='rejected')
        if kind == 'battle_rejection_notice_candidate':
            return dict(kind=kind, opcode_raw=0x30DE, values_raw=[r.randint(0, 5), r.randint(0, 70000)])
        if kind == 'unknown':
            return dict(kind=kind, complete=False)
        return dict(kind=kind, complete=False)

    def advance(self):
        r = self.r
        dt = r.expovariate(1 / 0.15)
        self.stamp = round(self.stamp + dt, 6)
        self.mono = round(self.mono + dt + r.uniform(-0.01, 0.01), 6)

    def record(self, decoded, direction='S2C', port=8000, session=None, stamp=None):
        server = '10.0.0.8'
        client = '10.42.1.2'
        session = self.session if session is None else session
        c2s = direction == 'C2S'
        return dict(direction=direction, server_port=port, session=session,
                    unix_s=self.stamp if stamp is None else stamp,
                    src=client if c2s else server, sport=50000 + session if c2s else port,
                    dst=server if c2s else client, dport=port if c2s else 50000 + session,
                    opcode='0x%04X' % r_opcode(decoded['kind']), status='decoded',
                    captured_monotonic=self.mono, decoded=decoded)

    def steps(self, count):
        r = self.r
        produced = 0
        while produced < count:
            self.advance()
            roll = r.random()
            if roll < 0.01:
                yield dict(op='flag', flag=r.choice(['dead', 'checking_whisper']))
                produced += 1
                continue
            if roll < 0.015:
                yield dict(op='ack')
                produced += 1
                continue
            if roll < 0.025:
                # 재접속: 새 세션은 로그인 전환 신호로 시작한다.
                self.old_sessions.append(self.session)
                self.session += 1
                kind = r.choice(['player_id_candidate', 'game_entry_candidate', 'secondary_login_screen_candidate',
                                 'character_selection_candidate', 'entity_position_updates'])
                decoded = self.decoded() if kind == 'entity_position_updates' else (
                    dict(kind=kind, entity_id=self.player) if kind == 'player_id_candidate' else dict(kind=kind))
                if decoded == 'pair':
                    decoded = dict(kind='unknown')
                yield dict(op='record', record=self.record(decoded))
                produced += 1
                continue
            decoded = self.decoded()
            session = self.session
            if self.old_sessions and r.random() < 0.02:
                session = r.choice(self.old_sessions)
            stamp = self.stamp
            if r.random() < 0.03:
                stamp = round(stamp - r.uniform(0, 1.5), 6)
            if decoded == 'pair':
                actor = r.choice([self.player] + USERS + [0x0103])
                monster = r.choice(MONSTERS)
                high = 1 if r.random() < 0.9 else 2
                gap = r.choice([0.005, 0.01, 0.02, 0.03])
                yield dict(op='record', record=self.record(
                    dict(kind='entity_id_candidate', id_u32=(high << 16) | actor, id_low16=actor), session=session,
                    stamp=stamp))
                yield dict(op='record', record=self.record(
                    dict(kind='entity_id_candidate', id_u32=(1 << 16) | monster, id_low16=monster), session=session,
                    stamp=round(stamp + gap, 6)))
                produced += 2
                continue
            c2s_kinds = ('battle_start_request_candidate', 'battle_rejection_notice_candidate',
                         'client_movement_candidate')
            direction = 'C2S' if decoded['kind'] in c2s_kinds else 'S2C'
            port = 4011 if r.random() < 0.03 else 8000
            yield dict(op='record', record=self.record(decoded, direction, port, session, stamp))
            produced += 1


OPCODES = {
    'entity_position_updates': 0x03EE, 'entity_detail_candidate': 0x03F9, 'entity_container_candidate': 0x03F8,
    'entity_update_candidate': 0x03FA, 'battle_wait_signal_candidate': 0x0622, 'battle_roster_candidate': 0x044D,
    'battle_participants_candidate': 0x044E, 'battle_entry_candidate': 0x03F0, 'battle_end_candidate': 0x308C,
    'battle_end_notice_candidate': 0x32DF, 'battle_result_snapshot_candidate': 0x0FA4, 'satiety_candidate': 0x1772,
    'combat_mode': 0x0619, 'map_transition_candidate': 0x0709, 'character_selection_candidate': 0x753A,
    'player_id_candidate': 0x061B, 'secondary_login_screen_candidate': 0x7535,
    'secondary_login_transition_candidate': 0x0034, 'game_entry_candidate': 0x3201,
    'battle_rejection_response': 0x03F0, 'battle_rejection_notice_candidate': 0x30DE,
    'entity_name_or_metadata': 0x03FD, 'entity_id_candidate': 0x03FC,
}


def r_opcode(kind):
    return OPCODES.get(kind, 0x1234)


def summarize(state, end):
    w = state.world
    phase = state.phase()
    entities = []
    for ident, e in w.entities.items():
        engaged = w.engagements.get(ident)
        # 크기를 줄이려고 배열로 둔다: [id, x, y, seen, moved_at, type, subtype, name, [actor, stamp, hold_s]|null, wait, paired]
        entities.append([
            ident, e.x, e.y, e.seen, e.moved_at, e.type_code, e.subtype, e.name,
            None if engaged is None else [engaged['actor'], engaged['stamp'], engaged['hold_s']],
            w.wait_signals.get(ident), w.paired_wait_signals.get(ident)])
    target = state.battle_target
    return dict(
        phase=phase.value, blocked_reason=state.blocked_reason(), session=w.session, server_ip=w.server_ip,
        peer=None if state.peer is None else '%s:%s>%s:%s' % state.peer,
        login_step=state.login_step, player=w.player, map_name=w.map_name, combat=state.combat,
        combat_epoch=state.combat_epoch, field_confirmed=state.field_confirmed, dead=state.dead,
        checking_whisper=state.checking_whisper, rejected=state.rejected, satiety=w.satiety,
        ended_until=state.ended_until,
        rejection_notice=None if state.rejection_notice is None else list(state.rejection_notice),
        rejection_notice_until=state.rejection_notice_until,
        battle=w.battle, waiting_since=w.waiting_since, battle_number=state.battle_number,
        battle_started_at=state.battle_started_at, battle_entered=state.battle_entered_monotonic,
        battle_target=None if target is None else [target[0], target[1][0], target[1][1]],
        in_battle_cycle=state.in_battle_cycle, last_experience=w.last_experience,
        last_gains=[list(g) for g in w.last_gains], entities=entities,
        end=None if end is None else dict(source=end['source'],
                                          opcode=None if end.get('opcode') is None else int(end['opcode'], 16),
                                          field_entity=end.get('field_entity')))


def main():
    seed = int(sys.argv[1]) if len(sys.argv) > 1 else 20261126
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 2000
    gen = Generator(seed)
    state = CharacterState()
    state.capturing = True
    lines = []
    for step in gen.steps(count):
        mono = gen.mono
        end = None
        with patch('pi_app.state.time.monotonic', return_value=mono):
            if step['op'] == 'record':
                end = state.apply(step['record'])
            elif step['op'] == 'flag':
                setattr(state, step['flag'], not getattr(state, step['flag']))
            else:
                state.rejected = False
        step['mono'] = mono
        step['expect'] = summarize(state, end)
        lines.append(json.dumps(step, ensure_ascii=False, separators=(',', ':')))
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text('\n'.join(lines) + '\n', encoding='utf-8')
    print(f'{len(lines)} steps → {OUT} ({OUT.stat().st_size} bytes)')


if __name__ == '__main__':
    main()
