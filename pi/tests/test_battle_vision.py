import unittest
from unittest.mock import patch

import cv2
import numpy as np

from pi_app.battle_vision import BattleScene, HealthBar, attack_cursor, observe_battle_scene, visible_enemy_group
from pi_app.frame_analysis import classify_battle_frame
from detect_gersang_minimap import CAMERA_X2, CROP_X1, CROP_Y1, CROP_Y2, observe_camera


class BattleVisionTests(unittest.TestCase):
    def test_minimap_rectangle_uses_real_bottom_when_unit_dots_extend_the_bounds(self):
        roi = np.zeros((110, 219, 3), dtype=np.uint8)
        cv2.rectangle(roi, (110, 42), (173, 85), (200, 200, 200), 1)
        cv2.line(roi, (110, 86), (110, 89), (200, 200, 200), 1)
        center, _ = observe_camera(roi)
        self.assertIsNotNone(center)
        self.assertAlmostEqual(center[0], 141.5, delta=1)
        self.assertAlmostEqual(center[1], 63.5, delta=1)

    def test_dim_minimap_group_can_be_found_without_including_the_white_viewport(self):
        roi = np.zeros((110, 219, 3), dtype=np.uint8)
        cv2.rectangle(roi, (110, 42), (173, 85), (200, 200, 200), 1)
        cv2.rectangle(roi, (74, 62), (76, 64), (30, 27, 25), -1)
        self.assertNotIn(9, observe_camera(roi)[1])
        center, groups = observe_camera(roi, dim_directions=(3, 6, 9, 12))
        self.assertIsNotNone(center)
        self.assertEqual(groups, {9: [(75, 63)]})

    def test_opening_pattern_keeps_a_compact_merged_ally_group(self):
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
        roi = np.zeros((110, 219, 3), dtype=np.uint8)
        cv2.line(roi, (103, 57), (166, 57), (200, 200, 200), 1)
        cv2.line(roi, (103, 57), (103, 101), (200, 200, 200), 1)
        cv2.line(roi, (103, 101), (166, 101), (200, 200, 200), 1)
        center, _ = observe_camera(roi)
        self.assertIsNotNone(center)
        self.assertAlmostEqual(center[0], 134.5, delta=1)
        self.assertAlmostEqual(center[1], 79, delta=1)

    def test_detects_two_bar_sizes_including_a_partly_depleted_bar(self):
        frame = np.zeros((720, 1280, 3), dtype=np.uint8)
        frame[250:254, 605:662] = (43, 90, 220)
        frame[255:258, 605:662] = (210, 171, 140)
        frame[215:221, 425:469] = (43, 90, 220)
        frame[222:226, 425:531] = (210, 171, 140)
        frame[280:285, 700:800] = (43, 90, 220)  # Warm effect without a lower stripe.
        success, jpg = cv2.imencode('.jpg', frame, [cv2.IMWRITE_JPEG_QUALITY, 88])
        self.assertTrue(success)
        *_, scene = classify_battle_frame(jpg.tobytes(), 'camera')
        self.assertEqual(len(scene.bars), 2)
        self.assertAlmostEqual(scene.bars[0].rect[2], 106, delta=2)
        self.assertAlmostEqual(scene.bars[1].rect[2], 57, delta=2)

    def test_center_overlay_suppresses_health_bar_aim(self):
        frame = np.zeros((720, 1280, 3), dtype=np.uint8)
        frame[320:400, 520:760] = (187, 222, 239)
        frame[334:378, 615:671] = (18, 36, 56)
        self.assertEqual(observe_battle_scene(frame), BattleScene((), True))

    def test_opening_patterns_allow_only_me_and_two_other_groups(self):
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
        frame = np.zeros((720, 1280, 3), dtype=np.uint8)
        frame[180:185, 1024:1110] = (43, 90, 220)
        frame[186:189, 1024:1110] = (210, 171, 140)
        scene = observe_battle_scene(frame)
        self.assertEqual(len(scene.bars), 1)
        self.assertEqual(scene.bars[0].anchor[0], 1067)

    def test_bar_association_belongs_to_selected_enemy_not_another_group(self):
        other = HealthBar((584, 234, 105, 6), (640, 360))
        own = HealthBar((522, 238, 105, 6), (578, 360))
        wanted = HealthBar((650, 234, 105, 6), (702, 360))
        scene = BattleScene((other, own, wanted))
        match = visible_enemy_group(scene, (117, 61), [(121, 61)], [(113, 61), (117, 61)])
        self.assertIsNotNone(match)
        self.assertEqual(match.bars, (wanted,))

    def test_average_uses_every_visible_enemy_in_the_active_group(self):
        near_me = HealthBar((587, 371, 106, 6), (640, 500))
        near_line = HealthBar((677, 267, 106, 6), (730, 396))
        camera = (117, 61)
        own = (80, 56)
        points = ((117, 69.75), (123, 63.25))
        match = visible_enemy_group(BattleScene((near_me, near_line)), camera, points, [own])
        self.assertEqual(match.bars, (near_me, near_line))
        self.assertEqual(match.center, (685, 448))

    def test_lead_uses_desktop_pixels_toward_me_without_passing_me_or_the_playfield(self):
        self.assertEqual(attack_cursor((200, 400), (700, 400), 200), (850, 600))
        self.assertEqual(attack_cursor((680, 400), (700, 400), 200), (1020, 600))
        self.assertEqual(attack_cursor((180, 200), (190, 210), 0), (285, 315))
        self.assertEqual(attack_cursor((0, 0), (200, 200), 200), (240, 240))
        self.assertEqual(attack_cursor((1300, 400), (1119, 400), 200), (1679, 600))

