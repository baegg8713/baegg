"""전투 화면 판독(battle_vision·frame_analysis·detect_gersang_minimap)을 합성 이미지로 검증하는 단위 테스트입니다.

계층: 도구·테스트. 실제 캡처 대신 numpy·cv2 로 그린 1280x720 프레임이나
미니맵 ROI(219x110, 프레임의 CROP_X1:CAMERA_X2 × CROP_Y1:CROP_Y2)를 판독 함수에 넣는다.
색은 OpenCV 의 BGR 순서다. (43,90,220) 은 체력바의 붉은 윗줄, (210,171,140) 은 그 아래 푸른 줄로 쓰였다.
일부 테스트는 classify_battle_frame 이 JPEG 바이트를 받으므로 cv2.imencode 로 압축해 넘긴다.
"""
import unittest
from unittest.mock import patch

import cv2
import numpy as np

from pi_app.battle_vision import BattleScene, HealthBar, attack_cursor, observe_battle_scene, visible_enemy_group
from pi_app.frame_analysis import classify_battle_frame
from detect_gersang_minimap import CAMERA_X2, CROP_X1, CROP_Y1, CROP_Y2, observe_camera


class BattleVisionTests(unittest.TestCase):
    """합성 프레임으로 미니맵 카메라·부대 판독과 체력바 검출·조준 계산을 묶었습니다."""
    def test_minimap_rectangle_uses_real_bottom_when_unit_dots_extend_the_bounds(self):
        """흰 뷰포트 사각형 아래로 붙은 유닛 점이 있어도 사각형의 실제 아래 변으로 중심을 구하는지 검증합니다."""
        roi = np.zeros((110, 219, 3), dtype=np.uint8)
        cv2.rectangle(roi, (110, 42), (173, 85), (200, 200, 200), 1)
        cv2.line(roi, (110, 86), (110, 89), (200, 200, 200), 1)
        center, _ = observe_camera(roi)
        self.assertIsNotNone(center)
        self.assertAlmostEqual(center[0], 141.5, delta=1)
        self.assertAlmostEqual(center[1], 63.5, delta=1)

    def test_dim_minimap_group_can_be_found_without_including_the_white_viewport(self):
        """어두운 부대 점은 dim_directions 를 줄 때만 찾고 흰 뷰포트 테두리는 부대로 세지 않는지 검증합니다."""
        roi = np.zeros((110, 219, 3), dtype=np.uint8)
        cv2.rectangle(roi, (110, 42), (173, 85), (200, 200, 200), 1)
        cv2.rectangle(roi, (74, 62), (76, 64), (30, 27, 25), -1)
        self.assertNotIn(9, observe_camera(roi)[1])
        center, groups = observe_camera(roi, dim_directions=(3, 6, 9, 12))
        self.assertIsNotNone(center)
        self.assertEqual(groups, {9: [(75, 63)]})

    def test_opening_pattern_keeps_a_compact_merged_ally_group(self):
        """붙어서 한 덩어리가 된 아군 부대를 유지한 채 시작 패턴(내 방향 12, 상대 3·6)을 판독하는지 검증합니다."""
        frame = np.zeros((720, 1280, 3), dtype=np.uint8)
        roi = frame[CROP_Y1:CROP_Y2, CROP_X1:CAMERA_X2]
        cv2.rectangle(roi, (77, 15), (139, 59), (200, 200, 200), 1)
        cv2.rectangle(roi, (112, 31), (124, 39), (31, 26, 22), -1)
        cv2.rectangle(roi, (172, 58), (180, 64), (30, 70, 115), -1)
        cv2.rectangle(roi, (113, 83), (121, 89), (110, 70, 30), -1)
        _, jpeg = cv2.imencode('.jpg', frame, [cv2.IMWRITE_JPEG_QUALITY, 95])
        pattern, *_ = classify_battle_frame(jpeg.tobytes())
        self.assertIsNotNone(pattern)
        self.assertEqual(pattern[1:3], (12, (3, 6)))
        (x, y), = pattern[3]
        self.assertAlmostEqual(x, 118, delta=1)
        self.assertAlmostEqual(y, 35, delta=1)

    def test_camera_reads_a_full_size_viewport_with_one_faint_side(self):
        """한 변이 흐려 세 변만 보이는 원래 크기 뷰포트에서도 카메라 중심을 읽는지 검증합니다."""
        roi = np.zeros((110, 219, 3), dtype=np.uint8)
        cv2.line(roi, (103, 57), (166, 57), (200, 200, 200), 1)
        cv2.line(roi, (103, 57), (103, 101), (200, 200, 200), 1)
        cv2.line(roi, (103, 101), (166, 101), (200, 200, 200), 1)
        center, _ = observe_camera(roi)
        self.assertIsNotNone(center)
        self.assertAlmostEqual(center[0], 134.5, delta=1)
        self.assertAlmostEqual(center[1], 79, delta=1)

    def test_detects_two_bar_sizes_including_a_partly_depleted_bar(self):
        """크기가 다른 두 체력바(일부 닳은 것 포함)를 찾고 아래 줄무늬가 없는 붉은 효과는 무시하는지 검증합니다."""
        frame = np.zeros((720, 1280, 3), dtype=np.uint8)
        frame[250:254, 605:662] = (43, 90, 220)
        frame[255:258, 605:662] = (210, 171, 140)
        frame[215:221, 425:469] = (43, 90, 220)
        frame[222:226, 425:531] = (210, 171, 140)
        frame[280:285, 700:800] = (43, 90, 220)  # 아래 줄무늬가 없는 붉은 효과(체력바가 아니다).
        success, jpg = cv2.imencode('.jpg', frame, [cv2.IMWRITE_JPEG_QUALITY, 88])
        self.assertTrue(success)
        *_, scene = classify_battle_frame(jpg.tobytes(), 'camera')
        self.assertEqual(len(scene.bars), 2)
        self.assertAlmostEqual(scene.bars[0].rect[2], 106, delta=2)
        self.assertAlmostEqual(scene.bars[1].rect[2], 57, delta=2)

    def test_center_overlay_suppresses_health_bar_aim(self):
        """화면 가운데 밝은 오버레이가 있으면 체력바 없이 가림 표시만 한 장면을 돌려주는지 검증합니다."""
        frame = np.zeros((720, 1280, 3), dtype=np.uint8)
        frame[320:400, 520:760] = (187, 222, 239)
        frame[334:378, 615:671] = (18, 36, 56)
        self.assertEqual(observe_battle_scene(frame), BattleScene((), True))

    def test_opening_patterns_allow_only_me_and_two_other_groups(self):
        """아군 포함 3부대일 때만 시작 패턴을 인정하고 그 밖의 수는 부대 수를 알리며 거부하는지 검증합니다."""
        frame = np.zeros((720, 1280, 3), dtype=np.uint8)
        _, jpeg = cv2.imencode('.jpg', frame)
        observed = ((117, 32), {12: [(117, 32)], 3: [(176, 61)], 6: [(117, 86)], 9: [(59, 61)]})
        with patch('detect_gersang_minimap.detect_white_box', return_value=(12, [], {})):
            with patch('detect_gersang_minimap.observe_camera', return_value=observed):
                for others in ([], [3], [3, 6], [3, 6, 9]):
                    with patch('detect_gersang_minimap.detect_other_clusters', return_value=(others, [])):
                        pattern, detail, *_ = classify_battle_frame(jpeg.tobytes())
                    if len(others) == 2:
                        self.assertEqual(pattern[2], (3, 6))
                    else:
                        self.assertIsNone(pattern)
                        self.assertIn(f'아군 포함 {len(others) + 1}부대 감지', detail)

    def test_reads_health_bars_near_the_right_edge_of_the_playfield(self):
        """플레이 영역 오른쪽 끝 가까이의 체력바도 읽고 기준점을 바 가운데로 잡는지 검증합니다."""
        frame = np.zeros((720, 1280, 3), dtype=np.uint8)
        frame[180:185, 1024:1110] = (43, 90, 220)
        frame[186:189, 1024:1110] = (210, 171, 140)
        scene = observe_battle_scene(frame)
        self.assertEqual(len(scene.bars), 1)
        self.assertEqual(scene.bars[0].anchor[0], 1067)

    def test_bar_association_belongs_to_selected_enemy_not_another_group(self):
        """체력바를 고른 적 부대에만 대응시키고 다른 부대·아군의 바는 빼는지 검증합니다."""
        other = HealthBar((584, 234, 105, 6), (640, 360))
        own = HealthBar((522, 238, 105, 6), (578, 360))
        wanted = HealthBar((650, 234, 105, 6), (702, 360))
        scene = BattleScene((other, own, wanted))
        match = visible_enemy_group(scene, (117, 61), [(121, 61)], [(113, 61), (117, 61)])
        self.assertIsNotNone(match)
        self.assertEqual(match.bars, (wanted,))

    def test_average_uses_every_visible_enemy_in_the_active_group(self):
        """현재 부대에서 보이는 적 체력바 전부의 평균을 조준 중심으로 쓰는지 검증합니다."""
        near_me = HealthBar((587, 371, 106, 6), (640, 500))
        near_line = HealthBar((677, 267, 106, 6), (730, 396))
        camera = (117, 61)
        own = (80, 56)
        points = ((117, 69.75), (123, 63.25))
        match = visible_enemy_group(BattleScene((near_me, near_line)), camera, points, [own])
        self.assertEqual(match.bars, (near_me, near_line))
        self.assertEqual(match.center, (685, 448))

    def test_lead_uses_desktop_pixels_toward_me_without_passing_me_or_the_playfield(self):
        """리드(lead_px)를 데스크톱 픽셀로 나 쪽으로 당기되 나를 지나치거나 플레이 영역을 벗어나지 않는지 검증합니다."""
        self.assertEqual(attack_cursor((200, 400), (700, 400), 200), (850, 600))
        self.assertEqual(attack_cursor((680, 400), (700, 400), 200), (1020, 600))
        self.assertEqual(attack_cursor((180, 200), (190, 210), 0), (285, 315))
        self.assertEqual(attack_cursor((0, 0), (200, 200), 200), (240, 240))
        self.assertEqual(attack_cursor((1300, 400), (1119, 400), 200), (1679, 600))

