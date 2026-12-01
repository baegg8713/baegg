"""패킷 기반 사냥 대상 선정 규칙(pi_app.targeting.exclusion_reason, pi_app.hunting.Hunter)을 검증하는 테스트.

계층: 도구·테스트. GameState 에 가짜 해석 이벤트(event)를 넣어 이동·전투 신호·맵 이동에 따른 제외 사유와,
Hunter 가 가장 가까운 대상에 클릭 시퀀스를 제출하고 전투 신호에 취소하는지를 가짜 HID(Hid)로 확인한다.
"""
import unittest
from concurrent.futures import Future
from baegg.pi.pi_app.world import GameState, Entity
from baegg.pi.pi_app.state import CharacterState
from baegg.pi.pi_app.mapping import ScreenMapping
from baegg.pi.pi_app.hunting import Hunter
from baegg.pi.pi_app.targeting import exclusion_reason


# S2C 해석 이벤트 dict 를 만든다.
def event(kind, stamp=100, **fields):
    return dict(direction='S2C',server_port=8000,unix_s=stamp,session=1,decoded=dict(kind=kind,**fields))


# 제출된 시퀀스와 취소 횟수를 기록하는 가짜 HID.
class Hid:
    def __init__(self): self.calls=[]; self.cancelled=0
    def submit_sequence(self,steps, *, jitter=True):
        self.calls.append(steps); return Future()
    def cancel_sequence(self): self.cancelled+=1


class TargetTests(unittest.TestCase):
    """사냥 대상 제외 규칙과 Hunter 대상 선택 테스트 묶음."""
    def setUp(self):
        self.world=GameState()
        self.world.apply(event('player_id_candidate',entity_id=1))
        self.world.position(1,10,10,100)
        self.monster=self.world.position(0x8001,12,10,100)
        self.monster.type_code=0x44

    # 몬스터를 한 칸 옮겨 실제 이동을 만든다.
    def move(self,stamp=100.1):
        return self.world.position(0x8001,13,10,stamp)

    def test_first_sighting_and_unchanged_refresh_are_not_movement(self):
        """처음 보인 좌표와 같은 좌표 재수신은 이동으로 치지 않는지 검증한다."""
        self.assertIsNone(self.monster.moved_at)
        self.world.position(0x8001,12,10,100.2)
        self.assertIsNotNone(exclusion_reason(self.world,0x8001,self.monster,100.3))
        self.move(100.3)
        self.world.position(0x8001,13,10,100.9)
        self.assertEqual(self.monster.moved_at,100.3)
        self.assertIsNotNone(exclusion_reason(self.world,0x8001,self.monster,100.9))

    def test_real_movement_window_and_stale_packets(self):
        """실제 이동 후 0.5초 창 안에서만 대상이 되고, 과거 시각 패킷은 좌표·이동 시각을 덮지 않는지 검증한다."""
        self.move()
        self.assertIsNone(exclusion_reason(self.world,0x8001,self.monster,100.6))
        self.assertIsNotNone(exclusion_reason(self.world,0x8001,self.monster,100.601))
        self.world.position(0x8001,20,20,99)
        self.assertEqual((self.monster.x,self.monster.y),(13,10))
        self.assertEqual(self.monster.moved_at,100.1)

    def test_users_are_excluded_and_unclassified_objects_are_monster_candidates(self):
        """유저 타입(0x42·0x43)은 제외되고 미분류·기타 타입은 몬스터 후보가 되는지 검증한다."""
        self.move()
        for code in (0x42,0x43):
            self.monster.type_code=code
            self.assertIsNotNone(exclusion_reason(self.world,0x8001,self.monster,100.2))
        for code in (None,0x99,0x44,0x48,0x4A,0x4D):
            self.monster.type_code=code
            self.assertIsNone(exclusion_reason(self.world,0x8001,self.monster,100.2))

    def test_direct_signal_blocks_even_recently_moving_monster(self):
        """전투/대기 신호를 받은 몬스터는 최근 이동했어도 제외되는지 검증한다."""
        self.move()
        self.world.apply(event('battle_wait_signal_candidate',stamp=100.2,entity_id=0x8001))
        self.assertIn('전투/대기',exclusion_reason(self.world,0x8001,self.monster,100.3))
        self.world.position(0x8001,14,10,100.4)
        self.assertIsNotNone(exclusion_reason(self.world,0x8001,self.monster,100.4))

    def test_other_player_pair_stays_excluded_until_movement_after_hold(self):
        """다른 유저와 묶인 몬스터는 유지 시간 뒤 실제 이동이 있을 때까지 제외되는지 검증한다."""
        self.move()
        self.world.entities[2]=Entity(11,11,100,0x42)
        self.world.apply(event('entity_id_candidate',stamp=100.2,id_u32=0x10002,id_low16=2))
        self.world.apply(event('entity_id_candidate',stamp=100.21,id_u32=0x18001,id_low16=0x8001))
        self.assertIn('다른 유저',exclusion_reason(self.world,0x8001,self.monster,100.3))
        self.world.position(0x8001,14,10,110)
        self.assertIsNotNone(exclusion_reason(self.world,0x8001,self.monster,110))
        self.world.position(0x8001,14,10,112)
        self.assertIn(0x8001,self.world.engagements) # refresh is not movement
        self.world.position(0x8001,15,10,112.1)
        self.assertIsNone(exclusion_reason(self.world,0x8001,self.monster,112.2))

    def test_removal_and_map_transition_clear_motion_and_engagement(self):
        """개체 갱신(제거)과 맵 이동이 이동 기록과 교전 상태를 지우는지 검증한다."""
        self.move()
        self.world.apply(event('battle_wait_signal_candidate',stamp=100.2,entity_id=0x8001))
        self.world.apply(event('entity_update_candidate',stamp=100.3,entity_id=0x8001))
        self.assertNotIn(0x8001,self.world.engagements)
        self.assertIsNone(self.monster.moved_at)
        self.world.position(0x8001,14,10,101)
        self.assertIsNone(self.monster.moved_at)
        self.world.apply(event('map_transition_candidate',stamp=102))
        self.assertFalse(self.world.engagements)

    def test_field_type_memory_expires_and_cannot_cross_map_transition(self):
        """필드 상세로 기억한 타입이 만료되고 맵 이동을 넘어 이어지지 않는지 검증한다."""
        detail = dict(entity_id=0x8001, x_candidate=12, y_candidate=10, type_raw=0x48, subtype_raw=3)
        self.world.apply(event('entity_detail_candidate', **detail))
        self.world.entities.clear()
        self.assertIsNone(self.world.position(0x8001, 12, 10, 131).type_code)
        self.world.apply(event('entity_detail_candidate', stamp=132, **detail))
        self.world.apply(event('map_transition_candidate', stamp=133))
        self.assertIsNone(self.world.position(0x8001, 15, 10, 134).type_code)

    def test_nearest_eligible_only_and_inflight_battle_cancels(self):
        """자격 있는 가장 가까운 몬스터만 클릭하고, 진행 중 대상에 전투 신호가 오면 시퀀스를 취소하는지 검증한다."""
        state=CharacterState(); state.world=self.world; state.capturing=True
        state.field_confirmed=True; state.combat=True
        self.world.entities[2]=Entity(11,10,100,0x42,moved_at=100.1)
        self.world.entities[3]=Entity(11,10,100,0x44) # closer but stationary
        self.world.entities[0x8002]=Entity(11,10,100,0x44,moved_at=100.1)
        self.move()
        hunter=Hunter(); hunter.enabled=True; hid=Hid()
        hunter.field_character=(state,self.world.session,self.world.player)
        hunter.prepared_epoch=state.combat_epoch
        mapping=ScreenMapping(x_coeff=(10,0,960),y_coeff=(0,5,540))
        status={'absolute_mouse':True,'keyboard':True}
        hunter.tick(state,mapping,hid,status,100.2,1)
        self.assertEqual(hunter.target_id,0x8002)
        self.assertEqual(hid.calls[0][0],{'goto':{'x':970,'y':460}}) # -80 click offset
        self.world.apply(event('battle_wait_signal_candidate',stamp=100.25,entity_id=0x8002))
        hunter.tick(state,mapping,hid,status,100.3,1.1)
        self.assertGreater(hid.cancelled,0)


if __name__=='__main__': unittest.main()
