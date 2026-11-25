import subprocess
import unittest
from concurrent.futures import Future
from copy import deepcopy
from pathlib import Path
from queue import Queue
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import patch

import cv2
import numpy as np

from hid_sequence import validate_sequence
from pi_app.battle_camera import BattleCamera, arrow_pulse, plan_approach
from pi_app.battle_inputs import BattleInputs, DEFAULT_ATTACK, DEFAULT_RETURN, DEFAULT_RETREAT
from pi_app.battle_vision import BattleScene, HealthBar, project_target
from pi_app.decision import DecisionRuntime
from pi_app.frame_analysis import RETREAT_DIALOG, RETREAT_MENU, RETREAT_NO_OVERLAY
from pi_app.frame_input import ReceivedFrame


def actor_at(x=640, y=360):
    return BattleScene((HealthBar((x - 53, y - 129, 106, 6), (x, y)),))


def attack_at(x=960, y=540, *, returning=False):
    return [{'goto': {'x': x, 'y': y}}] + DEFAULT_ATTACK + (DEFAULT_RETURN if returning else [])


RETREAT_OPEN = DEFAULT_RETREAT['open']
RETREAT_CLICK = DEFAULT_RETREAT['click']
RETREAT_CONFIRM = DEFAULT_RETREAT['confirm']


def battle_camera(key, now):
    inputs = BattleInputs()
    for target in inputs.data['targets']:
        target['lead_px'] = 0
    return BattleCamera(key, now, inputs)


class BattlePolicyTests(unittest.TestCase):
    def setUp(self):
        directory = TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        self.calls = []
        self.cancels = []

        def submit(sequence, *, jitter):
            self.calls.append(sequence)
            return Future()

        hid = SimpleNamespace(submit_sequence=submit, cancel_sequence=lambda: self.cancels.append(True))
        self.runtime = DecisionRuntime(root, root, Queue(), SimpleNamespace(hid=hid), lambda _: None)
        self.addCleanup(self.runtime.close_logs)
        self.runtime.ble_status = {'running': True, 'keyboard': True, 'absolute_mouse': False}
        self.runtime.start_capture()
        with patch('pi_app.state.time.monotonic', return_value=100):
            self.runtime.apply_record({'direction': 'S2C', 'server_port': 8000, 'session': 1, 'unix_s': 1000,
                                       'decoded': {'kind': 'battle_entry_candidate', 'battle_marker': 4}})

    def test_16_second_limit_starts_at_entry_and_preempts_even_a_later_pending_attack(self):
        with patch('pi_app.decision.time.monotonic', return_value=100.1):
            self.runtime.advance_video('자동', 0)
        plan = self.runtime.battle_camera
        self.assertEqual(plan.battle_deadline, 116)
        plan.last_progress = 112
        plan.attack_pending = True
        self.runtime.manual_future = plan.future = Future()
        with patch('pi_app.decision.time.monotonic', return_value=115.99):
            self.runtime.advance_video('자동', 0)
        self.assertEqual(self.cancels, [])
        with patch('pi_app.decision.time.monotonic', return_value=116):
            self.runtime.advance_video('자동', 0)
        self.assertEqual(self.cancels, [True])
        self.assertEqual(self.calls, [])
        plan.future.set_result(SimpleNamespace(ok=False))
        with patch('pi_app.decision.time.monotonic', return_value=116.04):
            self.runtime.advance_video('자동', 0)
        self.assertEqual(self.calls, [RETREAT_OPEN])
        self.assertFalse(plan.attack_pending)

    def test_bad_group_count_sends_escape_before_starting_battle_sequence(self):
        state = self.runtime.state
        battle_key = (state, state.world.session, state.battle_number)
        timing = dict(frame_id=1, sequence=1, sender_ns=1, received_at=100.05, ready_at=100.07)
        camera = ((117, 31), {})
        for groups in ((), (3,), (3, 6, 9)):
            with self.subTest(groups=groups):
                self.runtime.battle_camera = None
                self.runtime.manual_future = None
                self.calls.clear()
                pattern = ('확정된 예외 패턴', 12, groups, None)
                frame = (battle_key, None, pattern, pattern[0], camera, 100.04, timing, None)
                with patch.object(self.runtime.frames, 'snapshot', return_value=('연결됨', frame, [frame])):
                    with patch('pi_app.decision.time.monotonic', return_value=100.1):
                        self.runtime.advance_video('자동', 0)
                self.assertEqual(self.calls, [RETREAT_OPEN])
                self.assertIn('3부대 조건', self.runtime.battle_camera.timeout_reason)

    def test_earlier_retreat_failure_is_retried_when_the_absolute_limit_arrives(self):
        with patch('pi_app.decision.time.monotonic', return_value=101):
            self.runtime.advance_video('자동', 0)
        plan = self.runtime.battle_camera
        plan.finished = True
        plan.retreat_stage = 'failed'
        with patch('pi_app.decision.time.monotonic', return_value=114.9):
            self.runtime.advance_video('자동', 0)
        self.assertEqual(self.calls, [])
        with patch('pi_app.decision.time.monotonic', return_value=116):
            self.runtime.advance_video('자동', 0)
        self.assertEqual(self.calls, [RETREAT_OPEN])
        self.assertTrue(plan.retreat_at_limit)

    def test_rejection_requests_a_single_twenty_second_recording(self):
        value = {'direction': 'C2S', 'server_port': 8000, 'session': 1, 'unix_s': 1000,
                 'decoded': {'kind': 'battle_rejection_notice_candidate', 'values_raw': (4, 0)}}
        with patch('pi_app.decision.time.monotonic', return_value=101):
            self.runtime.apply_record(value)
            self.runtime.advance_video('무시', 0)
        request = self.runtime.frames.request()
        self.assertEqual((request.rate, request.record_until), (20, 121))
        self.assertIsNotNone(request.recording)
        with patch('pi_app.decision.time.monotonic', return_value=120.9):
            self.runtime.apply_record(value)
            self.runtime.advance_video('무시', 0)
            self.assertEqual(self.runtime.frames.request(), request)
        with patch('pi_app.decision.time.monotonic', return_value=121):
            self.runtime.advance_video('무시', 0)
        self.assertIsNone(self.runtime.frames.request().recording)

    def test_rejection_14_stops_automation_until_user_rearms(self):
        self.runtime.hunter.enabled = True
        packet = {'server_port': 8000, 'session': 1, 'unix_s': 1001}
        self.runtime.apply_record(dict(packet, direction='C2S', decoded={
            'kind': 'battle_rejection_notice_candidate', 'values_raw': (4, 0)}))
        self.assertTrue(self.runtime.hunter.enabled)
        self.runtime.apply_record(dict(packet, direction='S2C', decoded={
            'kind': 'battle_rejection_response', 'code_raw': 14}))
        self.assertTrue(self.runtime.rejection_paused)
        self.assertEqual(self.cancels, [True])
        self.assertFalse(self.runtime.hunter.enabled)
        with self.assertRaises(ValueError):
            self.runtime.run_sequence([{'keyboard': 'e'}])
        self.runtime.mapping.x_coeff = (1, 0, 0)
        self.runtime.ble_status['absolute_mouse'] = True
        self.runtime.start_hunting(0)
        self.assertFalse(self.runtime.rejection_paused)
        self.assertTrue(self.runtime.hunter.enabled)

    @patch('pi_app.decision.subprocess.run')
    def test_rejection_14_overwrites_one_png_even_while_already_paused(self, run):
        packet = {'direction': 'S2C', 'server_port': 8000, 'session': 1, 'unix_s': 1001,
                  'decoded': {'kind': 'battle_rejection_response', 'code_raw': 14}}
        feed = self.runtime.frames
        connection = feed.connected()
        path = self.runtime.log_dir / '14' / 'reason.png'
        command = ['/home/pi/stprocess/.venv/bin/python', '/home/pi/ocr_app/stprocess.py']
        run.side_effect = [subprocess.CalledProcessError(2, command), None]
        for value, expected_log in ((20, '사진 후처리 실패 · 종료 코드 2'), (120, '사진 후처리 완료')):
            self.runtime.apply_record(packet)
            request = feed.request()
            self.assertTrue(request.reason)
            self.assertEqual(request.rate, 1)
            self.assertIsNone(self.runtime.rejection_recording)
            image = np.full((720, 1280, 3), value, dtype=np.uint8)
            _, jpg = cv2.imencode('.jpg', image)
            feed.offer(ReceivedFrame(request, connection, jpg.tobytes(), True, '', 1, {}))
            self.assertIn('사진 저장 ·', self.runtime.events.get(timeout=3)[1])
            self.assertIn(expected_log, self.runtime.events.get(timeout=3)[1])
            run.assert_called_once_with(command, check=True)
            run.reset_mock()
            raw = path.read_bytes()
            self.assertTrue(raw.startswith(b'\x89PNG\r\n\x1a\n'))
            saved = cv2.imdecode(np.frombuffer(raw, dtype=np.uint8), cv2.IMREAD_COLOR)
            self.assertTrue(np.array_equal(image, saved))
            self.assertFalse(feed.request().reason)
        self.assertEqual(set(path.parent.iterdir()), {path})


class BattleCameraTests(unittest.TestCase):
    def test_approach_moves_only_to_bring_the_projected_target_into_view(self):
        transitions = (
            ((176, 61), (117, 86), 'left'),
            ((117, 86), (117, 61), 'up'),
            ((117, 31), (117, 61), 'down'),
        )
        for center, target, expected in transitions:
            with self.subTest(center=center, target=target):
                projected = project_target(center, target)
                self.assertEqual(plan_approach(projected, {}, set(), 50), (expected, 50, None))
        self.assertIsNone(plan_approach((840, 420), {}, set(), 50))

    def test_startup_uses_q_and_six_then_right_clicks(self):
        points = {3: (760, 540), 6: (960, 340), 9: (1160, 540), 12: (960, 740)}
        for me, (x, y) in points.items():
            with self.subTest(me=me):
                battle = battle_camera('battle', 1)
                enemy = 9 if me != 9 else 3
                center = (117, 61)
                battle.set_pattern(me, (enemy,), (center,), (1, center, {}))
                sequence = battle.next_sequence(None, 1)
                validate_sequence(sequence, 1920, 1080)
                self.assertEqual([step for step in sequence if 'wait' not in step], [
                    {'keyboard': 'q'}, {'keyboard': '6'}, {'goto': {'x': x, 'y': y}}, {'click': 1},
                ])

    def test_attack_order_is_clockwise_from_me_with_opposite_last(self):
        cases = ((3, (12, 9, 6), (6, 12, 9)), (6, (3, 9, 12), (9, 3, 12)),
                 (9, (3, 6, 12), (12, 6, 3)), (12, (9, 6, 3), (3, 9, 6)),
                 (3, (12, 6), (6, 12)), (6, (12, 3), (3, 12)))
        for me, groups, expected in cases:
            with self.subTest(me=me, groups=groups):
                battle = battle_camera('battle', 1)
                battle.set_pattern(me, groups, ())
                self.assertEqual(battle.groups, expected)

    def test_uses_fresh_feedback_and_relearns_a_different_map_scale(self):
        for displacement in (4, 8):
            with self.subTest(displacement=displacement):
                battle = battle_camera('battle', 1)
                center = (117, 80)
                points = {12: [(117, 80 - displacement - 10)]}
                battle.set_pattern(6, (12,), (center,), (1, center, points))
                battle.next_sequence(None, 1)
                self.assertEqual(battle.next_sequence((2, center, points), 2), arrow_pulse('up', 50))
                self.assertEqual(battle.movement_rates(), {})
                battle.future = Future()
                after = (117, 80 - displacement)
                self.assertIsNone(battle.next_sequence((2.05, after, points), 2.05))
                battle.input_finished_at = 2.11
                battle.future.set_result(SimpleNamespace(ok=True))
                self.assertIsNone(battle.next_sequence((2.12, after, points), 2.12))
                self.assertEqual(battle.next_sequence((2.2, after, points), 2.2), arrow_pulse('up', 50))
                self.assertEqual(battle.last_feedback['sample_px_per_ms'], displacement / 50)
                self.assertEqual(battle.last_feedback['sample_px_per_press'], displacement)
                battle.future = Future()
                battle.input_finished_at = 2.41
                battle.future.set_result(SimpleNamespace(ok=True))
                centered = (117, after[1] - displacement)
                self.assertEqual(battle.next_sequence((2.5, centered, points), 2.5, scene=actor_at()), attack_at())

    def test_feedback_frame_updates_the_group_but_keeps_the_opening_own_center(self):
        battle = battle_camera('battle', 1)
        before = (117, 80)
        opening = {6: [before], 12: [(117, 61)]}
        battle.set_pattern(6, (12,), (before,), (1, before, opening))
        battle.next_sequence(None, 1)
        self.assertEqual(battle.next_sequence((2, before, opening), 2), arrow_pulse('up', 50))
        battle.future = Future()
        battle.input_finished_at = 2.15
        battle.future.set_result(SimpleNamespace(ok=True))
        updated = {6: [(117, 79)], 12: [(118, 64)]}
        sequence = battle.next_sequence((2.2, (117, 72), updated), 2.2, scene=actor_at(656, 232))
        self.assertEqual(sequence, attack_at(984, 348))
        self.assertEqual(battle.last_aim['live_group_points'], ((118, 64),))
        self.assertAlmostEqual(battle.last_aim['target'][0], 118, delta=.1)
        self.assertEqual(battle.last_aim['own_center'], before)
        self.assertEqual(battle.allies, ((117, 79),))

    def test_no_movement_uses_another_axis_and_does_not_learn_a_zero_rate(self):
        battle = battle_camera('battle', 1)
        center, target = (175, 61), (117, 85)
        points = {6: [target]}
        battle.set_pattern(3, (6,), (center,), (1, center, points))
        battle.next_sequence(None, 1)
        self.assertEqual(battle.next_sequence((2, center, points), 2), arrow_pulse('left', 50))
        battle.future = Future()
        battle.input_finished_at = 2.11
        battle.future.set_result(SimpleNamespace(ok=True))
        self.assertIsNone(battle.next_sequence((2.2, center, points), 2.2))
        self.assertEqual(battle.next_sequence((2.4, center, points), 2.4), arrow_pulse('down', 50))
        self.assertEqual(battle.movement_rates(), {})
        self.assertIsNone(battle.last_feedback['sample_px_per_ms'])

    def test_attack_retry_preserves_the_wait_and_does_not_resend_e(self):
        for completed, expected in ((3, [{'wait': 2000}] + DEFAULT_RETURN), (4, DEFAULT_RETURN)):
            with self.subTest(completed=completed):
                battle = battle_camera('battle', 1)
                points = {3: [(140, 61)], 12: [(117, 30)]}
                battle.set_pattern(6, (3, 12), ((60, 61),), (1, (60, 61), points))
                battle.next_sequence(None, 1)
                self.assertEqual(battle.next_sequence((2, (140, 61), points), 2, scene=actor_at()),
                                 attack_at(returning=True))
                battle.future = Future()
                battle.future.set_result(SimpleNamespace(ok=False, steps_completed=completed))
                self.assertEqual(battle.next_sequence(None, 3), expected)
                self.assertEqual(battle.index, 0)

    def test_attack_retry_does_not_repeat_a_press_accepted_before_keyup_failed(self):
        battle = battle_camera('battle', 0)
        points = {3: [(140, 61)]}
        battle.set_pattern(9, (3,), ((59, 61),), (1, (59, 61), points))
        battle.next_sequence(None, 1)
        self.assertEqual(battle.next_sequence((2, (140, 61), points), 2, scene=actor_at()), attack_at())
        battle.future = Future()
        battle.future.set_result(SimpleNamespace(ok=False, steps_completed=2,
                                                reports=[{'step': 2, 'accepted': True, 'pressed': True}]))
        self.assertEqual(battle.next_sequence(None, 3), [{'wait': 2000}])

    def test_settings_reload_and_apply_to_each_group_without_replacing_queued_inputs(self):
        with TemporaryDirectory() as directory:
            path = Path(directory) / 'battle_inputs.json'
            settings = BattleInputs(path)
            points = {3: [(175, 65)], 9: [(59, 65)], 12: [(117, 33)]}
            own = ((117, 86),)
            battle = BattleCamera('battle', 0, settings)
            battle.set_pattern(6, (3, 9, 12), own, (1, own[0], points))

            data = deepcopy(settings.data)
            data['start'][1] = {'wait': 29}
            for index, entry in enumerate(data['targets']):
                entry.update(lead_px=60 + index * 65, pan_ms=57 + index * 9,
                             attack=[{'keyboard': 'e'}, {'wait': 2100 + index}])
            settings.save(data)
            loaded = BattleInputs(path)
            loaded.load()
            self.assertEqual(loaded.data, settings.data)
            self.assertEqual(battle.next_sequence(None, 1)[1], {'wait': 29})

            for index, direction in enumerate(battle.groups):
                target = points[direction][0]
                frame_time = 2 + index * 5
                move = battle.next_sequence((frame_time, own[0], points), frame_time)
                self.assertEqual(move[1], {'wait': data['targets'][index]['pan_ms']})
                battle.future = Future()
                battle.input_finished_at = frame_time + .08
                battle.future.set_result(SimpleNamespace(ok=True))
                seq = battle.next_sequence((frame_time + .15, target, points), frame_time + .15, scene=actor_at())
                self.assertAlmostEqual(battle.last_aim['applied_lead_px'], 60 + index * 65, delta=.8)
                self.assertEqual(seq[3], {'wait': 2100 + index})
                if index == 0:
                    changed = deepcopy(settings.data)
                    changed['targets'][0]['attack'][1] = {'wait': 3500}
                    settings.save(changed)
                    self.assertEqual(seq[3], {'wait': 2100})
                battle.future = Future()
                battle.future.set_result(SimpleNamespace(ok=True))
                battle.next_sequence(None, frame_time + 3)
            invalid = deepcopy(settings.data)
            invalid['targets'][1]['lead_px'] = -1
            with self.assertRaises(ValueError):
                settings.save(invalid)
            loaded.load()
            self.assertEqual(loaded.data['targets'][0]['attack'][1], {'wait': 3500})

    def test_attacks_and_returns_once_per_group_before_exiting(self):
        points = {3: (175, 65), 9: (59, 65), 12: (117, 33)}
        for directions in [(3, 9), (3, 9, 12)]:
            with self.subTest(directions=directions):
                battle = battle_camera('battle', 0)
                battle.set_pattern(6, directions[::-1], ((117, 86),),
                                   (.5, (117, 86), {d: [points[d]] for d in directions}))
                startup = battle.next_sequence(None, 1)
                validate_sequence(startup, 1920, 1080)
                now = 2.0
                for index, direction in enumerate(battle.groups):
                    point = points[direction]
                    attack = battle.next_sequence((now, point, {direction: [point]}), now, scene=actor_at())
                    self.assertEqual(attack, attack_at(returning=direction != battle.groups[-1]))
                    validate_sequence(attack, 1920, 1080)
                    self.assertEqual(battle.index, index)
                    battle.future = Future()
                    self.assertIsNone(battle.next_sequence(None, now + 3))
                    battle.future.set_result(SimpleNamespace(ok=True))
                    now += 3.6
                    action = battle.next_sequence(None, now)
                    if direction != battle.groups[-1]:
                        self.assertIsNone(action)
                        now += .1
                self.assertEqual(action, RETREAT_OPEN)
                validate_sequence(action, 1920, 1080)
                self.assertIsNone(battle.next_sequence(None, now + .1))

    def test_exits_after_six_seconds_without_pattern_or_target(self):
        for has_pattern in (False, True):
            with self.subTest(has_pattern=has_pattern):
                battle = battle_camera('battle', 10)
                if has_pattern:
                    battle.set_pattern(3, (9,), ((160, 60),), (10, (110, 60), {}))
                    battle.next_sequence(None, 10)
                    for now in (11, 13, 15.99):
                        self.assertIsNone(battle.next_sequence((now, (110, 60), {}), now))
                else:
                    self.assertIsNone(battle.next_sequence(None, 15.99))
                self.assertEqual(battle.next_sequence(None, 16), RETREAT_OPEN)

    def test_watchdog_moves_to_next_retreat_step_with_no_frame_only_after_success(self):
        battle = battle_camera('battle', 0)
        self.assertEqual(battle.next_sequence(None, 6), RETREAT_OPEN)
        battle.future = Future()
        battle.input_finished_at = 6.1
        battle.future.set_result(SimpleNamespace(ok=False))
        self.assertEqual(battle.next_sequence(None, 7.2), RETREAT_OPEN)
        battle.future = Future()
        battle.input_finished_at = 7.3
        battle.future.set_result(SimpleNamespace(ok=True))
        self.assertEqual(battle.next_sequence(None, 8.4), RETREAT_CLICK)
        battle.future = Future()
        battle.input_finished_at = 8.5
        battle.future.set_result(SimpleNamespace(ok=True))
        self.assertEqual(battle.next_sequence(None, 9.6), RETREAT_CONFIRM)

    def test_opening_search_uses_distinct_fresh_frames(self):
        battle = battle_camera('battle', 1)
        frame = (1.05, None, {})
        self.assertEqual(battle.next_sequence(frame, 1.05)[0], {'keydown': 'left'})
        self.assertIsNone(battle.next_sequence(frame, 1.10))
        self.assertEqual(battle.next_sequence((1.15, None, {}), 1.15)[0], {'keydown': 'right'})
        self.assertIsNone(battle.next_sequence((1.2, (100, 60), {}), 1.2))
        self.assertEqual(battle.next_sequence(None, 9), RETREAT_OPEN)

    def test_watchdog_cancels_pending_movement_then_exits_only_once(self):
        battle = battle_camera('battle', 0)
        battle.future = Future()
        self.assertTrue(battle.stalled(8))
        battle.timeout_reason = 'watchdog'
        self.assertIsNone(battle.next_sequence(None, 8))
        battle.future.set_result(SimpleNamespace(ok=False))
        self.assertEqual(battle.next_sequence(None, 8.1), RETREAT_OPEN)
        battle.future = Future()
        battle.future.set_result(SimpleNamespace(ok=True))
        self.assertIsNone(battle.next_sequence(None, 8.4))

    def test_retreat_waits_for_new_menu_and_confirmation_frames(self):
        battle = battle_camera('battle', 0)
        self.assertEqual(battle.next_sequence(None, 8), RETREAT_OPEN)
        battle.future = Future()
        self.assertIsNone(battle.next_sequence(None, 8.25, retreat_view=(8.2, RETREAT_MENU)))
        battle.input_finished_at = 8.3
        battle.future.set_result(SimpleNamespace(ok=True))
        self.assertIsNone(battle.next_sequence(None, 8.6, retreat_view=(8.28, RETREAT_MENU)))
        self.assertIsNone(battle.next_sequence(None, 8.6, retreat_view=(8.59, RETREAT_NO_OVERLAY)))
        self.assertEqual(battle.next_sequence(None, 8.7, retreat_view=(8.65, RETREAT_MENU)), RETREAT_CLICK)
        battle.future = Future()
        battle.input_finished_at = 8.8
        battle.future.set_result(SimpleNamespace(ok=True))
        self.assertIsNone(battle.next_sequence(None, 9, retreat_view=(8.95, RETREAT_DIALOG)))
        self.assertIsNone(battle.next_sequence(None, 9.1, retreat_view=(9.05, RETREAT_MENU)))
        self.assertEqual(battle.next_sequence(None, 9.2, retreat_view=(9.18, RETREAT_DIALOG)), RETREAT_CONFIRM)
        for sequence in (RETREAT_OPEN, RETREAT_CLICK, RETREAT_CONFIRM):
            validate_sequence(sequence, 1920, 1080)

    def test_missing_menu_retries_escape_once_without_clicking(self):
        battle = battle_camera('battle', 0)
        self.assertEqual(battle.next_sequence(None, 8), RETREAT_OPEN)
        self.assertEqual(battle.next_sequence(None, 9.1, retreat_view=(9, RETREAT_NO_OVERLAY)), RETREAT_OPEN)
        self.assertIsNone(battle.next_sequence(None, 10.2, retreat_view=(10.1, RETREAT_NO_OVERLAY)))
        self.assertEqual(battle.retreat_stage, 'failed')
        self.assertIn('시스템 메뉴 미검출', battle.detail)

    def test_missing_confirmation_retries_click_only_while_menu_is_visible(self):
        battle = battle_camera('battle', 0)
        battle.next_sequence(None, 8)
        self.assertEqual(battle.next_sequence(None, 8.4, retreat_view=(8.3, RETREAT_MENU)), RETREAT_CLICK)
        self.assertEqual(battle.next_sequence(None, 9.5, retreat_view=(9.49, RETREAT_MENU)), RETREAT_CLICK)
        self.assertIsNone(battle.next_sequence(None, 10.6, retreat_view=(10.58, RETREAT_MENU)))
        self.assertEqual(battle.retreat_stage, 'failed')
        self.assertIn('확인창 미검출', battle.detail)

    def test_later_group_tracks_across_directions_without_reseeding_opening_candidates(self):
        battle = battle_camera('battle', 1)
        opening = {3: [(150, 60)], 9: [(82, 60), (74, 60)]}
        battle.set_pattern(12, (3, 9), ((100, 80),), (1, (100, 60), opening))
        self.assertEqual(battle.candidate_groups[9]['candidates'], tuple(opening[9]))
        battle.next_sequence(None, 1)
        self.assertEqual(battle.next_sequence((1.1, (150, 60), opening), 1.1, scene=actor_at()),
                         attack_at(returning=True))
        battle.future = Future()
        battle.observe((2, (150, 60), {3: [(150, 60)], None: [(85, 60)], 9: [(76, 60)]}))
        battle.observe((3, (150, 60), {3: [(150, 60)], None: [(88, 60)], 9: [(80, 60)]}))
        self.assertEqual(set(battle.candidate_groups[9]['points']), {(88, 60), (80, 60)})
        battle.future.set_result(SimpleNamespace(ok=True))
        battle.next_sequence(None, 4.11)
        sequence = battle.next_sequence((4.2, (90, 60), {None: [(89, 60)], 9: [(81, 60)]}), 4.2, scene=actor_at())
        self.assertEqual(sequence, attack_at())
        self.assertEqual(battle.last_aim['candidate_points'], tuple(opening[9]))

    def test_off_center_enemy_triggers_mouse_aim_without_measuring_or_panning(self):
        battle = battle_camera('battle', 1)
        groups = {3: [(143, 70)], 9: [(68, 61)]}
        battle.set_pattern(9, (3,), groups[9], (1, (117, 61), groups))
        battle.next_sequence(None, 1)
        sequence = battle.next_sequence((2, (117, 61), groups), 2, scene=actor_at(1040, 504))
        self.assertEqual(sequence, attack_at(1560, 756))
        self.assertEqual(battle.last_aim['desktop_target'], (1560, 756))
        self.assertEqual(battle.last_aim['desktop_aim'], (1560, 756))
        self.assertEqual(battle.movement_rates(), {})
        validate_sequence(sequence, 1920, 1080)

    def test_pans_for_an_off_screen_enemy_and_stops_when_it_appears_at_the_edge(self):
        battle = battle_camera('battle', 1)
        groups = {3: [(153, 61)], 9: [(70, 61)]}
        battle.set_pattern(9, (3,), groups[9], (1, (117, 61), groups))
        battle.next_sequence(None, 1)
        self.assertEqual(battle.next_sequence((2, (117, 61), groups), 2), arrow_pulse('right', 50))
        battle.future = Future()
        self.assertIsNone(battle.next_sequence((2.05, (123, 61), groups), 2.05, scene=actor_at(1104, 360)))
        battle.input_finished_at = 2.06
        battle.future.set_result(SimpleNamespace(ok=True))
        self.assertEqual(battle.next_sequence((2.12, (123, 61), groups), 2.12, scene=actor_at(1104, 360)),
                         attack_at(1656, 540))

    def test_holds_camera_when_estimated_target_is_in_view_but_unconfirmed(self):
        battle = battle_camera('battle', 1)
        groups = {3: [(132, 61)], 9: [(68, 61)]}
        battle.set_pattern(9, (3,), groups[9], (1, (117, 61), groups))
        battle.next_sequence(None, 1)
        self.assertIsNone(battle.next_sequence((2, (117, 61), groups), 2))
        self.assertIsNone(battle.next_sequence((2.1, (117, 61), groups), 2.1,
                                               scene=BattleScene((), True)))
        self.assertFalse(battle.attack_pending)

    def test_health_bar_can_aim_at_a_group_that_left_its_opening_sector(self):
        battle = battle_camera('battle', 1)
        original = {9: [(85, 61)], 3: [(154, 61)]}
        battle.set_pattern(3, (9,), original[3], (1, (90, 61), original))
        battle.next_sequence(None, 1)
        updated = {None: [(96, 61)], 3: [(154, 61)]}
        self.assertEqual(battle.next_sequence((2, (96, 61), updated), 2, scene=actor_at()), attack_at())
        self.assertEqual(battle.target, (96, 61))
        self.assertEqual(battle.last_aim['live_group_points'], ((96, 61),))

    def test_centered_bar_requires_a_fresh_frame_and_must_belong_to_enemy(self):
        battle = battle_camera('battle', 1)
        opening = {3: [(140, 61)], 9: [(134, 61)]}
        battle.set_pattern(9, (3,), opening[9], (1, (134, 61), opening))
        battle.next_sequence(None, 1)
        self.assertIsNone(battle.next_sequence((2, (134, 61), opening), 2, scene=actor_at()))
        self.assertIsNone(battle.next_sequence((2.24, (140, 61), opening), 2.46, scene=actor_at()))
        self.assertIsNone(battle.next_sequence((2.50, (140, 61), opening), 2.50,
                                               scene=actor_at(), mouse_ready=False))
        self.assertEqual(battle.next_sequence((2.60, (140, 61), opening), 2.60, scene=actor_at()), attack_at())

    def test_next_group_only_plans_after_the_previous_batch_and_return(self):
        battle = battle_camera('battle', 1)
        points = {3: [(150, 60)], 9: [(60, 60)]}
        battle.set_pattern(12, (3, 9), ((100, 84),), (1, (100, 84), points))
        battle.next_sequence(None, 1)
        self.assertEqual(battle.next_sequence((2, (150, 60), points), 2, scene=actor_at()),
                         attack_at(returning=True))
        battle.future = Future()
        with patch('pi_app.battle_camera.plan_approach', side_effect=AssertionError('Unexpected movement calculation')):
            self.assertIsNone(battle.next_sequence((2.2, (150, 60), points), 2.2))
            battle.input_finished_at = 5.2
            battle.future.set_result(SimpleNamespace(ok=True))
            self.assertIsNone(battle.next_sequence((5.1, (150, 60), points), 5.21))
        next_batch = battle.next_sequence((5.3, (100, 84), points), 5.31)
        self.assertIn(next_batch[0], ({'keydown': 'left'}, {'keydown': 'up'}))
        self.assertEqual(battle.last_aim['direction'], 9)
        self.assertEqual(battle.last_aim['center'], (100, 84))

    def test_missing_dots_keep_the_last_group_guide_for_camera_search(self):
        battle = battle_camera('battle', 1)
        opening = {12: [(120, 32)], 9: [(70, 60), (64, 63)]}
        battle.set_pattern(12, (9,), opening[12], (1, (117, 61), opening))
        battle.next_sequence(None, 1)
        self.assertEqual(battle.next_sequence((2, (117, 61), {12: opening[12]}), 2), arrow_pulse('left', 50))
        self.assertEqual(battle.last_aim['minimap_guide'], (67, 61.5))
        self.assertEqual(battle.last_aim['live_group_points'], ())
        self.assertFalse(battle.attack_pending)

    def test_candidate_guide_uses_the_whole_group_and_keeps_me_center(self):
        battle = battle_camera('battle', 0)
        own = ((110, 90), (130, 90))
        enemy = ((82, 66), (84, 63), (70, 66))
        battle.set_pattern(6, (9,), own, (1, (120, 88), {6: own, 9: enemy}))
        self.assertEqual(battle.own_center, (120, 90))
        self.assertEqual(battle.candidate_groups[9]['candidates'], enemy)
        self.assertEqual(battle.candidate_groups[9]['guide'], (236 / 3, 65))
        self.assertIsNone(battle.target)

    def test_camera_aims_once_at_the_average_of_visible_monsters(self):
        battle = battle_camera('battle', 0)
        camera = (117, 61)
        own = ((80, 61),)
        opening = {9: own, 3: ((126, 61), (134, 63))}
        battle.set_pattern(9, (3,), own, (1, camera, opening))
        battle.next_sequence(None, 1)
        scene = BattleScene(actor_at(780, 360).bars + actor_at(900, 392).bars)
        attack = battle.next_sequence((2, camera, opening), 2, scene=scene)
        self.assertEqual(attack, attack_at(1260, 564))
        self.assertEqual(battle.last_aim['aim_segment'][1], (840, 376))
        self.assertEqual(len(battle.last_aim['matched_health_bars']), 2)
