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


def record(kind, stamp=100, session=1, **fields):
    return dict(direction='S2C',server_port=8000,unix_s=stamp,session=session,
                decoded=dict(kind=kind,**fields))


def ready():
    state=CharacterState(); state.capturing=True
    state.apply(record('player_id_candidate',entity_id=1))
    state.apply(record('entity_position_updates',updates=[dict(entity_id=1,x_candidate=10,y_candidate=10)]))
    state.apply(record('combat_mode',entity_id=1,combat=True))
    state.apply(record('satiety_candidate',current=2500))
    return state


class FakeHid:
    def __init__(self): self.calls=[]; self.cancelled=0
    def cancel_sequence(self): self.cancelled+=1
    def submit_sequence(self,seq, *, jitter=True):
        validate_sequence(seq,1920,1080)
        self.calls.append(seq); self.future=Future(); return self.future


class StateTests(unittest.TestCase):
    def test_client_battle_rejection_notice_formats_the_two_values(self):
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
        raw = bytes.fromhex('100028b95572416f73616e67353438f5')
        server_message = bytes.fromhex('100000de300000040000000000000000')
        for data, direction, port in ((raw[:-1], 'C2S', 8000), (raw, 'C2S', 4011),
                                      (server_message, 'S2C', 8000), (b'\x0f' + raw[1:], 'C2S', 8000)):
            with self.subTest(length=len(data), direction=direction, port=port):
                _, notice = decode(data, direction, port)
                self.assertNotEqual(notice['kind'], 'battle_rejection_notice_candidate')

    def test_no_scheduled_check_immediately_displays_ready(self):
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
        s=ready(); self.assertEqual(s.phase(100),Phase.FIELD_READY)
        s.apply(record('combat_mode',entity_id=2,combat=False))
        self.assertEqual(s.phase(100),Phase.FIELD_READY)
        s.apply(record('combat_mode',entity_id=1,combat=False))
        self.assertEqual(s.phase(100),Phase.FIELD_BLOCKED)
        self.assertEqual(s.phase(116),Phase.FIELD_BLOCKED)
        s.connection_closed=True
        self.assertEqual(s.phase(116),Phase.OFFLINE)

    def test_battle_end_immediately_returns_to_field(self):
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
        s = ready()
        entry = record('battle_entry_candidate', battle_marker=4)
        s.apply(dict(entry, captured_monotonic=143.9))
        s.apply(dict(entry, captured_monotonic=146.1))
        self.assertEqual(s.battle_entered_monotonic, 143.9)
        s.apply(record('battle_end_candidate'))
        self.assertIsNone(s.battle_entered_monotonic)

    def test_each_end_signal_returns_without_next_position_packet(self):
        for kind in ('battle_end_candidate','battle_end_notice_candidate','battle_result_snapshot_candidate'):
            with self.subTest(kind=kind):
                s=ready()
                s.apply(record('battle_entry_candidate',battle_marker=4,types_raw=[]))
                # Battle-space coordinates must not replace the saved field position.
                s.apply(record('entity_position_updates',stamp=101,updates=[dict(entity_id=1,x_candidate=1,y_candidate=2)]))
                s.apply(record(kind,stamp=102))
                self.assertEqual(s.phase(102),Phase.FIELD_READY)
                self.assertEqual((s.world.entities[1].x,s.world.entities[1].y),(10,10))
                s.world.entities[0x8001]=Entity(11,10,102,0x44)
                s.apply(record('battle_result_snapshot_candidate',stamp=103))
                self.assertIn(0x8001,s.world.entities)

    def test_field_monster_movement_ends_battle_without_experience_packet(self):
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
        s = ready()
        s.apply(record('battle_entry_candidate',stamp=101,battle_marker=4))
        entry = dict(entity_id=0x8009,x_candidate=17,y_candidate=20,type_raw=0x44)
        end = s.apply(record('entity_container_candidate',stamp=102,embedded_entities=[entry]))
        self.assertEqual(end['field_entity'],0x8009)
        self.assertEqual(s.world.entities[0x8009].type_code,0x44)

    def test_end_without_known_player_still_reports_general_field(self):
        s=CharacterState(); s.capturing=True
        s.apply(record('battle_end_candidate'))
        self.assertEqual(s.phase(100),Phase.FIELD_UNCONFIRMED)

    def test_map_and_reconnect_invalidate_permissions(self):
        s=ready(); s.apply(record('map_transition_candidate'))
        self.assertEqual(s.phase(100),Phase.UNKNOWN)
        s.apply(record('player_id_candidate',session=2,entity_id=8))
        self.assertIsNone(s.combat); self.assertFalse(s.field_confirmed)


class MappingTests(unittest.TestCase):
    def test_affine_offset_and_bounds(self):
        m=ScreenMapping(y_offset=10,samples=[[0,0,960,540],[10,0,1060,540],[0,10,960,590],[10,10,1060,590]])
        m.fit()
        self.assertEqual(m.project(100,100,110,110),(1060,590))
        self.assertEqual(m.click_target(100,100,110,110),(1060,600))
        self.assertLess(m.max_error,1e-6)
        m.viewport=[0,0,1000,1080]
        with self.assertRaises(ValueError): m.project(100,100,110,110)

    def test_collinear_rejected(self):
        m=ScreenMapping(samples=[[0,0,0,0],[1,1,5,5],[2,2,10,10]])
        with self.assertRaises(ValueError): m.fit()
        self.assertIsNone(m.x_coeff)

    def test_reported_player_offset_bug_and_neighbor(self):
        m=ScreenMapping(x_coeff=(45,-45,960),y_coeff=(24.5,24.5,540),y_offset=10)
        # Old code yielded (510,785) for the player itself.
        self.assertEqual(m.project(100,100,100,100),(960,540))
        self.assertEqual(m.project(100,100,101,100),(1005,564))
        self.assertEqual(m.click_target(100,100,101,100),(1005,574))
        m.y_offset=-10
        self.assertEqual(m.project(100,100,100,100),(960,540))
        self.assertEqual(m.project(100,100,101,100),(1005,564))
        self.assertEqual(m.click_target(100,100,101,100),(1005,554))

    def test_anchor_is_fixed_even_with_bad_legacy_intercept(self):
        m=ScreenMapping(x_coeff=(45,-45,510),y_coeff=(24.5,24.5,785))
        self.assertEqual(m.project(0,0,0,0),(960,540))

    def test_monster_click_bounds_apply_after_offset_and_include_endpoints(self):
        m=ScreenMapping(x_coeff=(1,0,0), y_coeff=(0,1,0), y_offset=-10)
        self.assertEqual(m.click_target(0,0,-710,-455),(250,75))
        self.assertEqual(m.click_target(0,0,640,360),(1600,890))
        for position in ((-711,-455),(-710,-456),(641,360),(640,361)):
            with self.subTest(position=position), self.assertRaisesRegex(ValueError, '클릭 범위'):
                m.click_target(0,0,*position)
        self.assertEqual(m.project(0,0,-711,-455),(249,85))


class HuntTests(unittest.TestCase):
    def setUp(self):
        self.state=ready(); self.hid=FakeHid(); self.hunt=Hunter(); self.hunt.enabled=True
        self.mapping=ScreenMapping(y_offset=10,x_coeff=(10,0,500),y_coeff=(0,5,400))
        self.status={'absolute_mouse':True,'keyboard':True}
        w=self.state.world
        self.hunt.field_character=(self.state,w.session,w.player)
        self.hunt.prepared_epoch=self.state.combat_epoch
        w.entities[2]=Entity(14,0,100,0x44,moved_at=100)
        w.entities[3]=Entity(11,10,100,0x44,moved_at=100)
        w.entities[4]=Entity(10,0,100,0x42) # player, never a target

    def tick(self,mono=1,now=100):
        return self.hunt.tick(self.state,self.mapping,self.hid,self.status,now,mono)

    def test_nearest_with_y_offset_cooldown_and_repeat(self):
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
        own = dict(body_offset=0, length=22, entity_id=0x13D0001,
                   x_candidate=10, y_candidate=10, type_raw=0x42, subtype_raw=14)
        # The 0x0FA4 snapshot carries compact field entries adjacent to the player.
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
        self.tick(); self.state.world.battle=True; self.tick(2)
        self.assertGreater(self.hid.cancelled,0)
        self.hid.future.set_result(SimpleNamespace(ok=False,status='cancelled',error='stopped'))
        self.tick(3); self.assertTrue(self.hunt.enabled)
        self.assertEqual(len(self.hid.calls),1)

    def test_movement_freshness_expiring_during_cursor_wait_does_not_cancel_click(self):
        self.tick(now=100.49)
        self.assertEqual(self.hid.calls[0][-1],{'click':1})
        self.tick(1.08,now=100.57)
        self.assertEqual(self.hid.cancelled,0)

    def test_transport_failure_disables(self):
        self.tick()
        self.hid.future.set_result(SimpleNamespace(ok=False,status='failed',error='disconnected'))
        self.tick(2); self.assertFalse(self.hunt.enabled)

    def test_unconfirmed_cursor_skips_one_click_without_disabling_or_locking_type(self):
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
        self.state.world.satiety=None
        self.state.world.position(3,12,10,9999.7)
        self.tick(now=10000)
        self.assertEqual(len(self.hid.calls),1)

    def test_unknown_mode_waits_for_own_packet_then_prepares_before_click(self):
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
        self.state.combat=False; self.tick()
        self.assertEqual(self.hid.calls,[[{'keyboard':'a'}]])
        self.hid.future.set_result(SimpleNamespace(ok=True))
        self.tick(3.99)
        self.assertEqual(len(self.hid.calls),1)
        self.tick(4)
        self.assertEqual(self.hid.calls,[[{'keyboard':'a'}]] * 2)

    def test_satiety_rolls_once_per_lower_band_and_uses_json(self):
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
