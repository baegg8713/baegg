"""pi_app 의 상태 판정·화면 좌표 변환·필드 사냥 규칙을 검증하는 단위 테스트입니다.

계층: 도구·테스트. 패킷을 tshark 로 받지 않고 해석이 끝난 기록(dict)을 직접 만들어 넣는다.
- StateTests: pi_app.state.CharacterState 에 기록을 적용해 Phase·display() 를 본다.
  전투 거부 통지는 packet_monitor_core.decode 로 실제 바이트를 해석해 넣는다.
- MappingTests: pi_app.mapping.ScreenMapping 의 투영(타일 → 1920x1080 데스크톱 픽셀)과 클릭 범위.
- HuntTests: pi_app.hunting.Hunter.tick 이 FakeHid 로 제출하는 입력 시퀀스를 본다.
시각은 tick 의 mono(단조 시각, 초)와 now(패킷 시각, 초)로 직접 넘겨 실제 시간을 기다리지 않는다.
실행: python3 -B -m unittest discover -s tests -q
"""
import struct
import unittest
from concurrent.futures import Future
from types import SimpleNamespace
from unittest.mock import patch
from pi_app.state import CharacterState, Phase
from pi_app.mapping import ScreenMapping
from pi_app.hunting import COMBAT_SETUP, Hunter
from pi_app.world import Entity
from hid_sequence import validate_sequence
from packet_monitor_core import PacketEvidence, SHORT_CLIENT_MASK, decode


# record 는 S2C·포트 8000 의 해석된 패킷 기록 하나를 만듭니다(kind·필드는 decoded 에 들어간다).
def record(kind, stamp=100, session=1, **fields):
    return dict(direction='S2C',server_port=8000,unix_s=stamp,session=session,
                decoded=dict(kind=kind,**fields))


# ready 는 플레이어·위치·전투 모드·포만감을 모두 받아 FIELD_READY 인 상태를 만듭니다.
def ready():
    state=CharacterState(); state.capturing=True
    state.apply(record('player_id_candidate',entity_id=1))
    state.apply(record('entity_position_updates',updates=[dict(entity_id=1,x_candidate=10,y_candidate=10)]))
    state.apply(record('combat_mode',entity_id=1,combat=True))
    state.apply(record('satiety_candidate',current=2500))
    return state


# FakeHid 는 HID 대역입니다. 제출한 시퀀스를 검증·기록하고 테스트가 결과를 채울 Future 를 돌려준다.
class FakeHid:
    def __init__(self): self.calls=[]; self.cancelled=0
    def cancel_sequence(self): self.cancelled+=1
    def submit_sequence(self,seq, *, jitter=True):
        validate_sequence(seq,1920,1080)
        self.calls.append(seq); self.future=Future(); return self.future


class StateTests(unittest.TestCase):
    """패킷 기록을 CharacterState 에 적용했을 때의 단계(Phase)·화면 표시 전이를 묶었습니다."""
    def test_client_battle_rejection_notice_formats_the_two_values(self):
        """C2S 전투 거부 통지(opcode 0x30DE)의 두 값을 마스크로 복원해 '[전투 거부(a,b)]' 꼬리표로 보이고 일정 시간 뒤 사라지는지 검증합니다."""
        captured = bytes.fromhex('100028b95572416f73616e67353438f5')
        s = ready()
        for values, now in (((4, 0), 100), ((1, 3), 101), ((2, 2), 102), ((256, 65537), 103)):
            with self.subTest(values=values), patch('pi_app.state.time.monotonic', return_value=now):
                body = bytes(value ^ mask for value, mask in zip(struct.pack('<II', *values), SHORT_CLIENT_MASK[4:]))
                raw = captured[:7] + body + captured[-1:]
                if values == (4, 0):
                    self.assertEqual(raw, captured)
                _, notice = decode(raw, 'C2S', 8000)
                self.assertEqual(notice['opcode_raw'], 0x30DE)
                s.apply(dict(direction='C2S', server_port=8000, session=2, decoded=notice))
                self.assertEqual(s.rejection_notice_tag(), f'[전투 거부({values[0]},{values[1]})]')
                self.assertEqual(s.display(), ('전투 가능', ''))
        with patch('pi_app.state.time.monotonic', return_value=108):
            self.assertEqual(s.rejection_notice_tag(), '')

    def test_client_rejection_notice_requires_the_captured_direction_and_message_size(self):
        """길이·방향·포트·첫 바이트가 캡처한 통지와 다르면 전투 거부 통지로 해석하지 않는지 검증합니다."""
        raw = bytes.fromhex('100028b95572416f73616e67353438f5')
        server_message = bytes.fromhex('100000de300000040000000000000000')
        for data, direction, port in ((raw[:-1], 'C2S', 8000), (raw, 'C2S', 4011),
                                      (server_message, 'S2C', 8000), (b'\x0f' + raw[1:], 'C2S', 8000)):
            with self.subTest(length=len(data), direction=direction, port=port):
                _, notice = decode(data, direction, port)
                self.assertNotEqual(notice['kind'], 'battle_rejection_notice_candidate')

    def test_no_scheduled_check_immediately_displays_ready(self):
        """포만감·전투 모드를 모를 때도 곧바로 '전투 가능'으로 보이고 귓속말 확인·전투 모드 꺼짐만 표시를 바꾸는지 검증합니다."""
        s = ready()
        s.world.satiety = None
        s.combat = None
        self.assertEqual(s.display(), ('전투 가능', ''))
        s.checking_whisper = True
        self.assertEqual(s.display(), ('전투 가능 상태 대기중', '귓속말 확인 중'))
        s.checking_whisper = False
        self.assertEqual(s.display(), ('전투 가능', ''))
        s.combat = False
        self.assertEqual(s.display()[0], '전투 불가')

    def test_display_cycle_and_rejection(self):
        """전투 요청 → 거부 → 재요청 → 진입 → 패턴 → 종료 → 포만감 0 순서로 화면 표시가 바뀌는지 검증합니다."""
        s = ready()
        request = dict(record('battle_start_request_candidate'), direction='C2S')
        s.apply(request)
        self.assertEqual(s.display()[0], '전투 대기')
        s.apply(record('battle_rejection_response'))
        self.assertEqual(s.display(), ('전투 불가', '전투 거부 패킷'))
        s.apply(record('combat_mode', entity_id=1, combat=True))
        self.assertEqual(s.display()[0], '전투 가능')
        s.apply(request)
        s.apply(record('battle_entry_candidate', battle_marker=4))
        self.assertEqual(s.display()[0], '전투 패턴 읽기')
        s.pattern = '테스트 배치'
        self.assertEqual(s.display(), ('전투', '테스트 배치'))
        s.apply(record('battle_end_candidate'))
        self.assertEqual(s.display()[0], '전투종료')
        self.assertIsNone(s.pattern)
        s.apply(record('satiety_candidate', current=0))
        self.assertEqual(s.display(), ('전투 불가', '포만감 0'))

    def test_login_and_manual_observations(self):
        """로그인 단계 패킷과 수동 관찰값(귓속말 확인 중·사망)이 표시에 반영되는지 검증합니다."""
        s = CharacterState()
        s.capturing = True
        s.apply(record('secondary_login_screen_candidate'))
        self.assertEqual(s.display(), ('게임 접속 시도 중', '2차 로그인 화면'))
        s.apply(record('character_selection_candidate'))
        self.assertEqual(s.display()[1], '캐릭터 선택 화면')
        s = ready()
        s.checking_whisper = True
        self.assertEqual(s.display(), ('전투 가능 상태 대기중', '귓속말 확인 중'))
        s.dead = True
        self.assertEqual(s.display(), ('전투 불가', '본캐릭터 사망'))

    def test_combat_and_stale_state(self):
        """다른 엔티티의 전투 모드는 무시하고 내 전투 모드 꺼짐·연결 종료만 단계를 바꾸는지 검증합니다."""
        s=ready(); self.assertEqual(s.phase(100),Phase.FIELD_READY)
        s.apply(record('combat_mode',entity_id=2,combat=False))
        self.assertEqual(s.phase(100),Phase.FIELD_READY)
        s.apply(record('combat_mode',entity_id=1,combat=False))
        self.assertEqual(s.phase(100),Phase.FIELD_BLOCKED)
        self.assertEqual(s.phase(116),Phase.FIELD_BLOCKED)
        s.connection_closed=True
        self.assertEqual(s.phase(116),Phase.OFFLINE)

    def test_battle_end_immediately_returns_to_field(self):
        """전투 종료 패킷을 받으면 다음 위치 패킷 없이 바로 FIELD_READY 로 돌아오고 필드 좌표가 보존되는지 검증합니다."""
        s=ready()
        s.apply(record('battle_wait_signal_candidate',entity_id=1))
        self.assertEqual(s.phase(100),Phase.WAITING)
        s.apply(record('battle_entry_candidate',battle_marker=4,types_raw=[]))
        self.assertEqual(s.phase(100),Phase.BATTLE)
        s.apply(record('battle_end_candidate'))
        self.assertEqual(s.phase(100),Phase.FIELD_READY)
        self.assertEqual((s.world.entities[1].x,s.world.entities[1].y),(10,10))
        s.apply(record('entity_position_updates',stamp=101,updates=[dict(entity_id=1,x_candidate=12,y_candidate=10)]))
        self.assertEqual(s.phase(101),Phase.FIELD_READY)

    def test_battle_entry_timer_uses_capture_time_and_duplicate_entry_does_not_reset_it(self):
        """전투 진입 시각은 캡처 시각을 쓰고 중복 진입 패킷이 그 시각을 덮어쓰지 않는지 검증합니다."""
        s = ready()
        entry = record('battle_entry_candidate', battle_marker=4)
        s.apply(dict(entry, captured_monotonic=143.9))
        s.apply(dict(entry, captured_monotonic=146.1))
        self.assertEqual(s.battle_entered_monotonic, 143.9)
        s.apply(record('battle_end_candidate'))
        self.assertIsNone(s.battle_entered_monotonic)

    def test_each_end_signal_returns_without_next_position_packet(self):
        """세 종류의 전투 종료 신호 각각이 필드로 되돌리고 전투 중 좌표가 필드 좌표를 덮지 않는지 검증합니다."""
        for kind in ('battle_end_candidate','battle_end_notice_candidate','battle_result_snapshot_candidate'):
            with self.subTest(kind=kind):
                s=ready()
                s.apply(record('battle_entry_candidate',battle_marker=4,types_raw=[]))
                # 전투 공간의 좌표가 저장해 둔 필드 위치를 덮어쓰면 안 된다.
                s.apply(record('entity_position_updates',stamp=101,updates=[dict(entity_id=1,x_candidate=1,y_candidate=2)]))
                s.apply(record(kind,stamp=102))
                self.assertEqual(s.phase(102),Phase.FIELD_READY)
                self.assertEqual((s.world.entities[1].x,s.world.entities[1].y),(10,10))
                s.world.entities[0x8001]=Entity(11,10,102,0x44)
                s.apply(record('battle_result_snapshot_candidate',stamp=103))
                self.assertIn(0x8001,s.world.entities)

    def test_field_monster_movement_ends_battle_without_experience_packet(self):
        """필드 몬스터의 위치 갱신만으로 전투 종료를 추정하고 필드 좌표를 되살리는지 검증합니다."""
        s = ready()
        s.apply(record('battle_entry_candidate', stamp=101,battle_marker=4))
        s.pattern = 'test pattern'
        movement = dict(entity_id=0x8001,x_candidate=14,y_candidate=20)
        s.apply(record('entity_position_updates',stamp=101,updates=[movement]))
        s.apply(record('entity_position_updates',stamp=101.5,
                       updates=[dict(entity_id=1,x_candidate=1,y_candidate=2)]))
        self.assertEqual(s.phase(102), Phase.BATTLE)
        end = s.apply(record('entity_position_updates',stamp=102,updates=[movement]))
        self.assertEqual(end['field_entity'],0x8001)
        self.assertEqual(s.display(),('전투종료','필드 복귀'))
        self.assertIsNone(s.pattern)
        self.assertEqual((s.world.entities[1].x,s.world.entities[1].y),(10,10))
        self.assertEqual((s.world.entities[0x8001].x,s.world.entities[0x8001].y),(14,20))
        s.apply(record('battle_end_candidate',stamp=103))
        self.assertIn(0x8001,s.world.entities)

    def test_field_monster_container_is_applied_after_inferred_end(self):
        """필드 몬스터를 담은 엔티티 컨테이너가 전투 종료를 추정한 뒤 월드에 반영되는지 검증합니다."""
        s = ready()
        s.apply(record('battle_entry_candidate',stamp=101,battle_marker=4))
        entry = dict(entity_id=0x8009,x_candidate=17,y_candidate=20,type_raw=0x44)
        end = s.apply(record('entity_container_candidate',stamp=102,embedded_entities=[entry]))
        self.assertEqual(end['field_entity'],0x8009)
        self.assertEqual(s.world.entities[0x8009].type_code,0x44)

    def test_end_without_known_player_still_reports_general_field(self):
        """내 캐릭터를 모르는 상태의 전투 종료는 FIELD_UNCONFIRMED 로 보고하는지 검증합니다."""
        s=CharacterState(); s.capturing=True
        s.apply(record('battle_end_candidate'))
        self.assertEqual(s.phase(100),Phase.FIELD_UNCONFIRMED)

    def test_map_and_reconnect_invalidate_permissions(self):
        """맵 이동·재접속이 전투 모드와 필드 확인 상태를 무효화하는지 검증합니다."""
        s=ready(); s.apply(record('map_transition_candidate'))
        self.assertEqual(s.phase(100),Phase.UNKNOWN)
        s.apply(record('player_id_candidate',session=2,entity_id=8))
        self.assertIsNone(s.combat); self.assertFalse(s.field_confirmed)


class MappingTests(unittest.TestCase):
    """게임 타일 좌표를 데스크톱 픽셀로 바꾸는 ScreenMapping 의 투영·클릭 범위를 묶었습니다."""
    def test_affine_offset_and_bounds(self):
        """샘플로 맞춘 아핀 변환이 투영·y 오프셋·뷰포트 범위 검사를 지키는지 검증합니다."""
        m=ScreenMapping(y_offset=10,samples=[[0,0,960,540],[10,0,1060,540],[0,10,960,590],[10,10,1060,590]])
        m.fit()
        self.assertEqual(m.project(100,100,110,110),(1060,590))
        self.assertEqual(m.click_target(100,100,110,110),(1060,600))
        self.assertLess(m.max_error,1e-6)
        m.viewport=[0,0,1000,1080]
        with self.assertRaises(ValueError): m.project(100,100,110,110)

    def test_collinear_rejected(self):
        """한 직선 위의 샘플로는 변환을 맞추지 않고 계수를 비워 두는지 검증합니다."""
        m=ScreenMapping(samples=[[0,0,0,0],[1,1,5,5],[2,2,10,10]])
        with self.assertRaises(ValueError): m.fit()
        self.assertIsNone(m.x_coeff)

    def test_reported_player_offset_bug_and_neighbor(self):
        """플레이어 자신은 화면 중앙에 투영되고 y 오프셋은 클릭 지점에만 더해지는지 검증합니다."""
        m=ScreenMapping(x_coeff=(45,-45,960),y_coeff=(24.5,24.5,540),y_offset=10)
        # 예전 코드는 플레이어 자신을 (510,785)로 투영했다.
        self.assertEqual(m.project(100,100,100,100),(960,540))
        self.assertEqual(m.project(100,100,101,100),(1005,564))
        self.assertEqual(m.click_target(100,100,101,100),(1005,574))
        m.y_offset=-10
        self.assertEqual(m.project(100,100,100,100),(960,540))
        self.assertEqual(m.project(100,100,101,100),(1005,564))
        self.assertEqual(m.click_target(100,100,101,100),(1005,554))

    def test_anchor_is_fixed_even_with_bad_legacy_intercept(self):
        """옛 설정의 잘못된 절편이 있어도 플레이어 기준점이 (960,540)에 고정되는지 검증합니다."""
        m=ScreenMapping(x_coeff=(45,-45,510),y_coeff=(24.5,24.5,785))
        self.assertEqual(m.project(0,0,0,0),(960,540))

    def test_monster_click_bounds_apply_after_offset_and_include_endpoints(self):
        """몬스터 클릭 범위 검사가 오프셋을 더한 뒤 끝점을 포함해 적용되는지 검증합니다."""
        m=ScreenMapping(x_coeff=(1,0,0), y_coeff=(0,1,0), y_offset=-10)
        self.assertEqual(m.click_target(0,0,-710,-455),(250,75))
        self.assertEqual(m.click_target(0,0,640,360),(1600,890))
        for position in ((-711,-455),(-710,-456),(641,360),(640,361)):
            with self.subTest(position=position), self.assertRaisesRegex(ValueError, '클릭 범위'):
                m.click_target(0,0,*position)
        self.assertEqual(m.project(0,0,-711,-455),(249,85))


class HuntTests(unittest.TestCase):
    """Hunter.tick 이 필드에서 몬스터 클릭·전투 모드 준비·포만감 회복 입력을 내는 규칙을 묶었습니다."""
    # setUp 은 사냥이 켜지고 전투 준비가 끝난 상태에 몬스터 2·3 과 다른 플레이어 4 를 둡니다.
    def setUp(self):
        self.state=ready(); self.hid=FakeHid(); self.hunt=Hunter(); self.hunt.enabled=True
        self.mapping=ScreenMapping(y_offset=10,x_coeff=(10,0,500),y_coeff=(0,5,400))
        self.status={'absolute_mouse':True,'keyboard':True}
        w=self.state.world
        self.hunt.field_character=(self.state,w.session,w.player)
        self.hunt.prepared_epoch=self.state.combat_epoch
        w.entities[2]=Entity(14,0,100,0x44,moved_at=100)
        w.entities[3]=Entity(11,10,100,0x44,moved_at=100)
        w.entities[4]=Entity(10,0,100,0x42) # 플레이어(0x42)는 절대 목표가 되지 않는다

    # tick 은 mono(단조 초)·now(패킷 초)를 정해 Hunter.tick 을 한 번 부릅니다.
    def tick(self,mono=1,now=100):
        return self.hunt.tick(self.state,self.mapping,self.hid,self.status,now,mono)

    def test_nearest_with_y_offset_cooldown_and_repeat(self):
        """가장 가까운 몬스터를 y 오프셋을 더해 클릭하고 지터가 섞인 간격 전에는 다시 클릭하지 않는지 검증합니다."""
        with patch('pi_app.hunting.random.uniform', return_value=.75) as jitter:
            self.tick()
        jitter.assert_called_once_with(.70, .80)
        self.assertEqual(self.hid.calls[0][0],{'goto':{'x':970,'y':550}})
        self.assertEqual(self.hid.calls[0][-1],{'click':1})
        self.tick(1.11); self.assertEqual(len(self.hid.calls),1)
        self.hid.future.set_result(SimpleNamespace(ok=True))
        self.tick(1.29)
        self.tick(1.74); self.assertEqual(len(self.hid.calls),1)
        self.tick(1.75); self.assertEqual(len(self.hid.calls),2)

    def test_click_type_survives_battle_and_rejects_closer_different_or_unknown_objects(self):
        """클릭한 몬스터 종류를 전투 뒤에도 기억하고 더 가깝더라도 다른·모르는 종류는 고르지 않는지 검증합니다."""
        self.state.world.entities[3].subtype = 5
        self.tick()
        self.hid.future.set_result(SimpleNamespace(ok=True))
        self.state.world.battle = True
        self.tick(1.31)
        self.assertEqual(self.hunt.last_clicked_type, (0x44, 5))
        self.state.world.battle = False
        self.state.world.entities.pop(3)
        self.state.world.entities[6] = Entity(11, 10, 100, 0x44, subtype=4, moved_at=100)
        self.state.world.entities[7] = Entity(11, 11, 100, None, moved_at=100)
        self.tick(2)
        self.assertEqual(len(self.hid.calls), 1)
        self.state.world.entities[8] = Entity(15, 10, 100, 0x44, subtype=5, moved_at=100)
        self.tick(2.1)
        self.assertEqual(self.hunt.target_id, 8)

    def test_first_end_result_repopulates_matching_moving_monster(self):
        """0x0FA4 결과 스냅샷의 compact 엔트리로 같은 종류 몬스터를 복원해 다음 목표로 고르는지 검증합니다."""
        own = dict(body_offset=0, length=22, entity_id=0x13D0001,
                   x_candidate=10, y_candidate=10, type_raw=0x42, subtype_raw=14)
        # 0x0FA4 스냅샷은 플레이어 엔트리 바로 뒤에 compact 형식의 필드 엔트리를 싣는다.
        # compact 는 id(u32)·x·y(u16)·type·subtype(u8) 뒤 12바이트 0 인 엔트리 하나를 만든다.
        def compact(ident, x, subtype):
            return struct.pack('<IHHBB12x', ident, x, 10, 0x49, subtype)

        matching, different = 0xA13A, 0xB093
        body = (bytes(22) + compact(0x13D0000 | different, 10, 0x84)
                + compact(0x13D0000 | matching, 14, 0x8A))
        details = PacketEvidence.adjacent_compact_entities(body, [own])
        self.assertEqual([d['subtype_raw'] for d in details], [0x84, 0x8A])
        self.hunt.last_clicked_type = (0x49, 0x8A)
        self.state.apply(record('battle_entry_candidate', stamp=101, battle_marker=4))
        self.state.apply(record('battle_result_snapshot_candidate', stamp=102,
                                embedded_entities=[own], compact_entities=details))
        self.assertEqual(self.state.world.entities[matching].subtype, 0x8A)
        self.state.apply(record('entity_position_updates', stamp=103, updates=[
            dict(entity_id=matching, x_candidate=15, y_candidate=10),
            dict(entity_id=different, x_candidate=11, y_candidate=10),
        ]))
        self.tick(self.state.ended_until + .1, now=103)
        self.assertEqual(self.hunt.target_id, matching)
        self.assertEqual(self.hid.calls[-1][-1], {'click': 1})

    def test_position_only_return_recovers_verified_field_type_without_reusing_coordinates(self):
        """위치 패킷만 돌아온 몬스터의 검증된 종류는 되살리되 옛 좌표는 재사용하지 않는지 검증합니다."""
        self.hunt.last_clicked_type = (0x48, 3)
        matching, replaced = 0x9BE0, 0x9DCA
        for ident in (matching, replaced):
            self.state.apply(record('entity_detail_candidate', entity_id=ident,
                                    x_candidate=13, y_candidate=10, type_raw=0x48, subtype_raw=3))
        self.state.apply(record('battle_entry_candidate', stamp=101, battle_marker=4))
        self.state.apply(record('entity_update_candidate', stamp=102, entity_id=replaced))
        self.state.apply(record('battle_end_candidate', stamp=103))
        self.assertNotIn(matching, self.state.world.entities)
        for stamp, matching_x in ((104, 13), (105, 14)):
            self.state.apply(record('entity_position_updates', stamp=stamp, updates=[
                dict(entity_id=matching, x_candidate=matching_x, y_candidate=10),
                dict(entity_id=replaced, x_candidate=11 + stamp % 2, y_candidate=10),
            ]))
        fresh = self.state.world.entities
        self.assertEqual((fresh[matching].subtype, fresh[matching].moved_at), (3, 105))
        self.assertIsNone(fresh[replaced].type_code)
        self.tick(self.state.ended_until + .1, now=105)
        self.assertEqual(self.hunt.target_id, matching)

    def test_confirmed_manual_battle_adopts_new_type_and_ignores_other_players(self):
        """사용자가 직접 들어간 전투의 상대 종류를 새 목표 종류로 받아들이고 다른 플레이어의 상대는 무시하는지 검증합니다."""
        self.hunt.last_clicked_type = (0x48, 3)
        new_target, other_target, same_type = 0x9BE0, 0x9DCA, 0xB220
        for ident, subtype in ((new_target, 110), (other_target, 3), (same_type, 110)):
            self.state.apply(record('entity_detail_candidate', stamp=101, entity_id=ident,
                                    x_candidate=13, y_candidate=10, type_raw=0x48, subtype_raw=subtype))
        for stamp, player, ident in ((102, 1, new_target), (103, 5, other_target)):
            self.state.apply(record('entity_id_candidate', stamp=stamp, id_low16=player,
                                    id_u32=0x10000 | player))
            self.state.apply(record('entity_id_candidate', stamp=stamp + .005, id_low16=ident,
                                    id_u32=0x10000 | ident))
        self.state.apply(record('battle_entry_candidate', stamp=106.5, battle_marker=4))
        self.tick(now=106.5)
        self.assertEqual(self.hunt.last_clicked_type, (0x48, 110))
        self.assertEqual(len(self.hid.calls), 0)
        self.state.apply(record('battle_end_candidate', stamp=110))
        for stamp, x in ((111, 12), (112, 13)):
            self.state.apply(record('entity_position_updates', stamp=stamp, updates=[
                dict(entity_id=same_type, x_candidate=x + 1, y_candidate=10),
                dict(entity_id=other_target, x_candidate=x, y_candidate=10),
            ]))
        self.tick(self.state.ended_until + .1, now=112)
        self.assertEqual(self.hunt.target_id, same_type)

    def test_stale_no_connection_satiety_and_stop(self):
        """포만감 부족·HID 미연결·연결 종료·stop 상태에서 클릭을 보내지 않는지 검증합니다."""
        self.hunt.min_satiety=1
        self.state.world.satiety=0; self.tick()
        self.assertEqual(self.hid.calls[0][0],{'keyboard':'i'})
        self.hid.future.set_result(SimpleNamespace(ok=True))
        self.state.world.satiety=2500; self.status={}; self.tick(2)
        self.assertEqual(len(self.hid.calls),1)
        self.status={'absolute_mouse':True,'keyboard':True}; self.state.connection_closed=True
        self.tick(3,now=116); self.assertEqual(len(self.hid.calls),1)
        self.hunt.stop(self.hid); self.tick(4); self.assertEqual(len(self.hid.calls),1)

    def test_battle_interrupts_without_disarming(self):
        """전투가 시작되면 진행 중 입력을 취소하되 자동 사냥은 켜 둔 채로 두는지 검증합니다."""
        self.tick(); self.state.world.battle=True; self.tick(2)
        self.assertGreater(self.hid.cancelled,0)
        self.hid.future.set_result(SimpleNamespace(ok=False,status='cancelled',error='stopped'))
        self.tick(3); self.assertTrue(self.hunt.enabled)
        self.assertEqual(len(self.hid.calls),1)

    def test_movement_freshness_expiring_during_cursor_wait_does_not_cancel_click(self):
        """커서 이동을 기다리는 사이 이동 신선도가 지나도 클릭을 취소하지 않는지 검증합니다."""
        self.tick(now=100.49)
        self.assertEqual(self.hid.calls[0][-1],{'click':1})
        self.tick(1.08,now=100.57)
        self.assertEqual(self.hid.cancelled,0)

    def test_transport_failure_disables(self):
        """HID 전송 실패(연결 끊김)면 자동 사냥을 끄는지 검증합니다."""
        self.tick()
        self.hid.future.set_result(SimpleNamespace(ok=False,status='failed',error='disconnected'))
        self.tick(2); self.assertFalse(self.hunt.enabled)

    def test_unconfirmed_cursor_skips_one_click_without_disabling_or_locking_type(self):
        """커서 위치를 확인하지 못한 클릭은 한 번 건너뛰고 사냥을 끄거나 종류를 고정하지 않는지 검증합니다."""
        self.tick()
        self.hid.future.set_result(SimpleNamespace(ok=False, status='cursor_unconfirmed', error='actual (50,60)'))
        self.assertIn('actual (50,60)', self.tick(2))
        self.assertTrue(self.hunt.enabled)
        self.assertIsNone(self.hunt.last_clicked_type)
        self.tick(2.99)
        self.assertEqual(len(self.hid.calls), 1)
        self.tick(3)
        self.assertEqual(len(self.hid.calls), 2)

    def test_stationary_entities_do_not_expire_and_unknown_satiety_default_allows(self):
        """멈춰 있는 몬스터는 오래돼도 목표가 되고 포만감을 모르면 클릭을 허용하는지 검증합니다."""
        self.state.world.satiety=None
        self.state.world.position(3,12,10,9999.7)
        self.tick(now=10000)
        self.assertEqual(len(self.hid.calls),1)

    def test_unknown_mode_waits_for_own_packet_then_prepares_before_click(self):
        """전투 모드를 모르면 'a' 로 확인하고 내 패킷을 기다린 뒤 COMBAT_SETUP 으로 준비하고서야 클릭하는지 검증합니다."""
        self.state.combat=None
        w=self.state.world; w.entities={1:w.entities[1],0x8001:Entity(11,10,100,0x44,moved_at=100)}
        self.assertEqual(self.state.phase(200),Phase.FIELD_UNCONFIRMED)
        self.tick()
        self.hid.future.set_result(SimpleNamespace(ok=True))
        self.state.apply(record('combat_mode',entity_id=2,combat=True))
        self.tick(2)
        self.assertEqual(self.hid.calls,[[{'keyboard':'a'}]])
        self.state.apply(record('combat_mode',entity_id=1,combat=True))
        self.tick(2.5)
        self.assertEqual(len(self.hid.calls),1)
        self.tick(3)
        self.assertEqual(self.hid.calls[-1],COMBAT_SETUP)
        self.tick(3.5)
        self.assertEqual(len(self.hid.calls),2)
        self.hid.future.set_result(SimpleNamespace(ok=True))
        self.state.apply(record('combat_mode',entity_id=1,combat=True))
        self.tick(6)
        self.assertEqual(self.hid.calls[-1][-1],{'click':1})

    def test_explicit_combat_disabled_never_clicks(self):
        """전투 모드가 꺼졌다고 확인되면 클릭 없이 'a' 를 재시도 간격마다 보내는지 검증합니다."""
        self.state.combat=False; self.tick()
        self.assertEqual(self.hid.calls,[[{'keyboard':'a'}]])
        self.hid.future.set_result(SimpleNamespace(ok=True))
        self.tick(3.99)
        self.assertEqual(len(self.hid.calls),1)
        self.tick(4)
        self.assertEqual(self.hid.calls,[[{'keyboard':'a'}]] * 2)

    def test_satiety_rolls_once_per_lower_band_and_uses_json(self):
        """포만감이 낮은 구간에 들어갈 때마다 한 번만 확률을 굴리고 포만감.json 시퀀스를 쓰는지 검증합니다."""
        self.state.world.entities={1:self.state.world.entities[1]}
        with patch('pi_app.hunting.random.random',side_effect=(.5,.79)) as roll:
            for stamp, satiety in enumerate((2001,2000,1900,1000,999,500,499,450),1):
                self.state.apply(record('satiety_candidate',stamp=stamp,current=satiety))
                self.tick(stamp)
                if self.hunt.future and not self.hunt.future.done():
                    self.hunt.future.set_result(SimpleNamespace(ok=True))
            self.assertEqual(roll.call_count,2)
        self.assertEqual(len(self.hid.calls),2)
        self.assertEqual(self.hid.calls[0][0],{'keyboard':'i'})
        self.assertEqual(self.hid.calls[0],self.hid.calls[1])

    def test_five_minutes_on_field_runs_esc_twice_then_satiety(self):
        """필드에 5분 머물면 esc 두 번 뒤 포만감 시퀀스를 한 번 실행하는지 검증합니다."""
        self.state.world.entities = {1: self.state.world.entities[1]}
        self.tick(10)
        self.tick(309.99)
        self.assertEqual(self.hid.calls, [])
        self.tick(310)
        self.assertEqual(self.hid.calls[0][:4], [{'keyboard': 'esc'}, {'wait': 2000},
                                                  {'keyboard': 'esc'}, {'wait': 250}])
        self.assertEqual(self.hid.calls[0][4:], self.hunt.satiety_sequence())
        self.hid.future.set_result(SimpleNamespace(ok=True))
        self.tick(315)
        self.tick(400)
        self.assertEqual(len(self.hid.calls), 1)


if __name__ == '__main__': unittest.main()
