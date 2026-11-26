"""화면 모서리 보정(pi_app.corner_calibration.CornerCalibration)과 ScreenMapping 적용을 검증하는 테스트.

계층: 도구·테스트. SimpleNamespace 로 만든 가짜 world 에 내 캐릭터 좌표와 C2S 이동 패킷을 흘려
보정 기록의 시작·끝, 수동 완료, 전투 취소, 축 방향 판정, 저장·복원, y_offset 독립성을 확인한다.
"""
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from pi_app.corner_calibration import CornerCalibration
from pi_app.mapping import ScreenMapping
from pi_app.world import Entity


class CornerTests(unittest.TestCase):
    """모서리 보정 기록·적용 테스트 묶음."""
    def setUp(self):
        self.world=SimpleNamespace(player=1,entities={1:Entity(100,100,100)},server_ip='server',battle=False,waiting_since=None)
        self.cal=CornerCalibration()

    # 서버로 가는 C2S 이동 표식 이벤트를 만든다.
    def movement_packet(self,stamp,dst='server'):
        return dict(direction='C2S',dst=dst,unix_s=stamp,decoded={'kind':'client_movement_candidate'})

    # 내 캐릭터 좌표를 바꾸고 좌표 갱신 이벤트를 보정에 넘긴다.
    def position(self,stamp,x,y):
        own=self.world.entities[1]; own.x=x; own.y=y; own.seen=stamp
        self.cal.observe(dict(direction='S2C',unix_s=stamp,decoded={'kind':'entity_position_updates'}),self.world,stamp)

    # 시작 → 이동 표식 → 도착 → 수동 완료로 기록 하나를 만든다.
    def move(self,stamp,start):
        self.position(stamp,*start)
        self.cal.begin(self.world,stamp)
        self.cal.observe(self.movement_packet(stamp+.1),self.world,stamp+.1)
        self.position(stamp+1,start[0]-15,start[1]-5)
        self.assertFalse(self.cal.tick(self.world,stamp+2))
        self.assertFalse(self.cal.tick(self.world,stamp+3.6))
        self.assertTrue(self.cal.active)
        self.assertTrue(self.cal.finish(self.world,stamp+3.6))
        self.assertFalse(self.cal.active)

    def test_independent_records_reposition_ignored_manual_apply_and_persistence(self):
        """기록 네 개가 독립으로 쌓이고 자동 적용되지 않으며, 수동 적용·저장·복원이 일관되는지 검증한다."""
        mapping=ScreenMapping(y_offset=0)
        for stamp,start in [(100,(100,100)),(110,(250,340)),(120,(400,250)),(130,(200,500))]:
            self.cal.observe(self.movement_packet(stamp-1),self.world,stamp-1)
            self.move(stamp,start)
        self.assertEqual(len(self.cal.records),4)
        self.assertEqual(self.cal.records[1]['start'],[250,340])
        self.assertEqual(self.cal.records[1]['end'],[235,335])
        self.assertIsNone(mapping.x_coeff)  # Never auto-apply, even at 3 or 4.
        self.cal.apply(mapping)
        self.assertEqual(mapping.project(100,100,85,95),(240,0))
        self.assertEqual(mapping.project(100,100,100,100),(960,540))
        with self.assertRaises(ValueError): mapping.project(100,100,80,100)
        with tempfile.TemporaryDirectory() as tmp:
            path=Path(tmp)/'mapping.json'; mapping.save(path)
            loaded=ScreenMapping.load(path)
            self.assertEqual(loaded.viewport,[240,0,1680,1080])
            self.assertEqual(loaded.project(100,100,85,95),(240,0))
            record_path=Path(tmp)/'records.json'; self.cal.save(record_path)
            restored=CornerCalibration(); restored.load(record_path)
            self.assertEqual(restored.records,self.cal.records)

    def test_three_records_required(self):
        """기록이 3개 미만이면 적용이 ValueError 로 거부되는지 검증한다."""
        self.move(100,(100,100)); self.move(110,(200,200))
        with self.assertRaises(ValueError): self.cal.apply(ScreenMapping())

    def test_unarmed_and_other_server_ignored(self):
        """보정을 시작하기 전 이동과 다른 서버로 간 이동 패킷은 무시되는지 검증한다."""
        self.cal.observe(self.movement_packet(100),self.world,100)
        self.position(101,90,90)
        self.assertFalse(self.cal.tick(self.world,105)); self.assertEqual(self.cal.records,[])
        self.cal.begin(self.world,105)
        self.cal.observe(self.movement_packet(106,'other'),self.world,106)
        self.assertIsNone(self.cal.pending['clicked'])

    def test_multiple_movement_markers_do_not_cancel_record(self):
        """이동 표식이 여러 번 와도 진행 중인 기록이 취소되지 않는지 검증한다."""
        self.move(100,(100,100))
        self.position(110,250,250); self.cal.begin(self.world,110)
        self.cal.observe(self.movement_packet(110.1),self.world,110.1)
        self.cal.observe(self.movement_packet(111),self.world,111)
        self.assertTrue(self.cal.active); self.assertEqual(len(self.cal.records),1)

    def test_missing_c2s_marker_still_tracks_own_position_and_manual_finish(self):
        """C2S 이동 표식이 없어도 내 좌표를 추적하고 수동 완료로 기록되는지 검증한다."""
        self.cal.begin(self.world,100)
        self.position(101,85,95)
        self.cal.tick(self.world,105)
        self.assertIn('내 좌표 수신 1회',self.cal.message)
        self.assertTrue(self.cal.finish(self.world,105))
        self.assertEqual(self.cal.records[-1]['end'],[85,95])
        self.assertEqual(self.cal.records[-1]['finish_source'],'manual')

    def test_manual_finish_rejects_stale_or_missing_own_position(self):
        """새 내 좌표가 없거나 내 캐릭터를 못 찾으면 수동 완료가 거부되는지 검증한다."""
        self.cal.begin(self.world,100)
        with self.assertRaisesRegex(ValueError,'새로 수신'):
            self.cal.finish(self.world,110)
        self.world.entities.clear()
        self.cal.tick(self.world,111)
        self.assertIn('찾지 못했습니다',self.cal.message)
        with self.assertRaisesRegex(ValueError,'찾지 못했습니다'):
            self.cal.finish(self.world,111)
        self.assertFalse(self.cal.records)

    def test_other_entity_updates_do_not_count_as_own(self):
        """다른 개체의 좌표 갱신은 내 좌표 수신으로 세지 않는지 검증한다."""
        self.cal.begin(self.world,100)
        self.world.entities[2]=Entity(85,95,101)
        self.cal.observe(dict(direction='S2C',unix_s=101,decoded={'kind':'entity_position_updates'}),self.world,101)
        self.assertEqual(self.cal.pending['updates'],0)
        with self.assertRaises(ValueError): self.cal.finish(self.world,101)

    def test_no_auto_finish_or_timeout_and_latest_position_is_saved(self):
        """오래 지나도 자동 완료·시간 초과가 없고 완료 때 가장 최근 좌표가 저장되는지 검증한다."""
        self.cal.begin(self.world,100)
        self.position(101,85,95)
        self.cal.tick(self.world,200)
        self.assertTrue(self.cal.active); self.assertFalse(self.cal.records)
        self.position(201,84,94)
        self.cal.finish(self.world,202)
        self.assertEqual(self.cal.records[-1]['end'],[84,94])

    def test_battle_cancel_preserves_completed_records(self):
        """전투가 시작되면 진행 중 기록만 취소되고 완료된 기록은 남는지 검증한다."""
        self.move(100,(100,100))
        self.position(110,250,250); self.cal.begin(self.world,110)
        self.world.battle=True; self.cal.tick(self.world,111)
        self.assertFalse(self.cal.active); self.assertEqual(len(self.cal.records),1)

    def test_inconsistent_records_rejected(self):
        """서로 맞지 않는 기록이 섞이면 적용이 거부되는지 검증한다."""
        self.move(100,(100,100)); self.move(110,(200,200)); self.move(120,(300,300))
        self.cal.records[-1]['end']=[299,298]
        with self.assertRaises(ValueError): self.cal.apply(ScreenMapping())

    def test_reverse_world_axes_are_measured_instead_of_assumed(self):
        """월드 축 방향이 반대여도 가정하지 않고 기록에서 재서 적용하는지 검증한다."""
        self.cal.records=[dict(start=[100,100],end=[115,105]) for _ in range(3)]
        m=ScreenMapping(y_offset=0)
        self.cal.apply(m)
        self.assertEqual(m.project(100,100,115,105),(240,0))
        self.assertEqual(m.project(100,100,100,100),(960,540))

    def test_conflicting_axis_directions_rejected_cleanly(self):
        """축 방향이 서로 반대인 기록이 섞이면 명확한 오류로 거부되는지 검증한다."""
        self.cal.records=[dict(start=[100,100],end=end) for end in ([85,95],[85,95],[115,105],[115,105])]
        with self.assertRaisesRegex(ValueError,'방향이 서로 반대'):
            self.cal.apply(ScreenMapping())

    def test_y_offset_does_not_affect_records_or_calibration(self):
        """y_offset 이 기록과 보정 계수에 영향을 주지 않고 클릭 위치에만 더해지는지 검증한다."""
        self.move(100,(100,100)); self.move(110,(200,200)); self.move(120,(300,300))
        records_before=[dict(r) for r in self.cal.records]
        m1,m2=ScreenMapping(y_offset=-200),ScreenMapping(y_offset=300)
        self.cal.apply(m1); self.cal.apply(m2)
        self.assertEqual(self.cal.records,records_before)
        self.assertEqual(m1.x_coeff,m2.x_coeff)
        self.assertEqual(m1.y_coeff,m2.y_coeff)
        self.assertEqual(m1.project(100,100,100,100),(960,540))
        self.assertEqual(m1.project(100,100,100,100),m2.project(100,100,100,100))
        self.assertEqual(m1.click_target(100,100,100,100),(960,340))
        self.assertEqual(m2.click_target(100,100,100,100),(960,840))


if __name__=='__main__': unittest.main()
