"""영상 해석 계층(pi_app.frame_input.FrameInterpretation)과 네이티브 HID 계층(pi_app.native_hid)을 검증하는 테스트.

계층: 도구·테스트. FrameInterpretation 은 classify_battle_frame 을 patch 해 해석 스레드의 최신 프레임 교체·요청 세대 검사를 본다.
NativeHidTests 는 PI_HID_TEST_BINARY 환경 변수로 지정한 네이티브 실행 파일을 simulate 모드로 띄울 때만 실행된다.
"""
import os
from pathlib import Path
import queue
import threading
import time
import unittest
from unittest.mock import patch

from pi_app.frame_input import FrameInterpretation, ReceivedFrame
from pi_app.native_hid import NativeHidController


class FrameInterpretationTests(unittest.TestCase):
    """FrameInterpretation 의 해석 스레드·프레임 교체·요청 세대 테스트 묶음."""
    def test_group_count_initial_pattern_requires_two_consecutive_matching_results(self):
        """진입 패턴은 같은 판독이 두 번 연속 나와야 확정되는지 검증한다."""
        valid = ('12시', 12, (3, 6), ((117, 31),))
        camera = ((117, 31), {})
        invalid = '예외 패턴 · 아군 포함 4부대'
        observations = iter(((None, invalid, 12, camera, None),
                             (valid, '미니맵 판독 완료', 12, camera, None),
                             (valid, '미니맵 판독 완료', 12, camera, None)))
        with patch('pi_app.frame_input.classify_battle_frame', side_effect=lambda *_: next(observations)):
            frames = FrameInterpretation()
            try:
                frames.configure(('battle',), 10, 'pattern')
                request = frames.request()
                connection = frames.connected()
                for stamp, expected in ((1, None), (2, None), (3, valid)):
                    frames.offer(ReceivedFrame(request, connection, b'frame', True, '', stamp, {}))
                    until = time.monotonic() + 2
                    while time.monotonic() < until:
                        latest = frames.snapshot()[1]
                        if latest and latest[5] == stamp:
                            break
                        time.sleep(.01)
                    else:
                        self.fail(f'frame {stamp} was not interpreted')
                    self.assertEqual(latest[2], expected)
            finally:
                frames.close()

    def test_latest_pending_frame_replaces_the_previous_one_while_analysis_is_busy(self):
        """해석 중 들어온 프레임은 모두 보관되지만 해석은 가장 최근 대기 프레임만 하는지 검증한다."""
        entered, release = threading.Event(), threading.Event()
        archive = queue.Queue()
        analyzed = []

        # 첫 프레임에서 release 가 설정될 때까지 해석을 붙잡는 가짜 판독.
        def classify(jpeg, mode):
            analyzed.append(jpeg)
            if jpeg == b'first':
                entered.set()
                self.assertTrue(release.wait(3))
            return None, 'ready', None, None, None

        with patch('pi_app.frame_input.classify_battle_frame', side_effect=classify):
            frames = FrameInterpretation(lambda token, jpeg, timing: archive.put((token, jpeg)))
            try:
                frames.configure(('battle',), 20, 'camera', 123, 10)
                request = frames.request()
                connection = frames.connected()
                frames.offer(ReceivedFrame(request, connection, b'first', True, '', 1, {}))
                self.assertTrue(entered.wait(3))
                frames.offer(ReceivedFrame(request, connection, b'second', True, '', 2, {}))
                frames.offer(ReceivedFrame(request, connection, b'third', True, '', 3, {}))
                release.set()
                self.assertEqual([archive.get(timeout=3) for _ in range(3)],
                                 [(123, b'first'), (123, b'second'), (123, b'third')])
                deadline = time.monotonic() + 2
                while analyzed != [b'first', b'third'] and time.monotonic() < deadline:
                    time.sleep(.01)
                self.assertEqual(analyzed, [b'first', b'third'])
            finally:
                release.set()
                frames.close()

    def test_frame_from_a_previous_request_is_not_published(self):
        """요청 설정이 바뀐 뒤 도착한 이전 요청의 프레임은 게시·보관되지 않는지 검증한다."""
        archive = queue.Queue()
        frames = FrameInterpretation(lambda *args: archive.put(args))
        try:
            frames.configure(('old',), 10, 'pattern')
            request = frames.request()
            connection = frames.connected()
            frames.configure(('new',), 10, 'camera')
            frames.offer(ReceivedFrame(request, connection, b'invalid JPEG', True, '', 1, {}))
            self.assertIsNone(frames.snapshot()[1])
        finally:
            frames.close()
        self.assertTrue(archive.empty())


@unittest.skipUnless(os.environ.get('PI_HID_TEST_BINARY'), 'set PI_HID_TEST_BINARY to run the simulated native transport')
class NativeHidTests(unittest.TestCase):
    """네이티브 HID 실행 파일(simulate 모드)의 실행·취소·커서 확인 테스트 묶음."""
    def setUp(self):
        self.hid = NativeHidController(Path(os.environ['PI_HID_TEST_BINARY']), simulate=True)
        self.hid.start()
        self.addCleanup(self.hid.stop)

    def test_keyboard_mouse_and_text_reports_execute_on_one_cpu(self):
        """마우스·키보드·문자열 리포트가 한 CPU 에서 순서와 대기 시간대로 실행되는지 검증한다."""
        plan = [{'goto': {'x': 960, 'y': 540}}, {'wait': 10}, {'click': 2}, {'wait': 10},
                {'keydown': 'right'}, {'wait': 50}, {'keyup': 'right'}, {'wait': 10},
                {'keyboard_string': {'text': '한', 'layout': 'ko_2set', 'interval_ms': 20}}]
        result = self.hid.submit_sequence(plan, jitter=False).result(timeout=5)
        self.assertTrue(result.ok, result.error)
        self.assertEqual(result.steps_completed, len(plan))
        self.assertEqual({report['cpu'] for report in result.reports}, {self.hid.status()['io_cpu']})
        self.assertEqual([(r['channel'], r['pressed']) for r in result.reports[:5]],
                         [('absolute mouse', False), ('absolute mouse', True), ('absolute mouse', False),
                          ('keyboard', True), ('keyboard', False)])
        self.assertEqual([row['actual_ms'] for row in result.waits], [10, 10, 50, 10])

    def test_cancelling_a_wait_releases_held_input_without_replaying_the_sequence(self):
        """대기 중 취소하면 눌린 키만 해제되고 시퀀스를 다시 실행하지 않으며, 실행 중 새 요청은 busy 인지 검증한다."""
        current = self.hid.submit_sequence([{'keydown': 'shift'}, {'wait': 5000}, {'keyup': 'shift'}], jitter=False)
        busy = self.hid.submit_sequence([{'keyboard': 'e'}], jitter=False).result(timeout=1)
        self.assertEqual(busy.status, 'busy')
        deadline = time.monotonic() + 2
        while self.hid.status()['reports_sent'] == 0 and time.monotonic() < deadline:
            time.sleep(.01)
        self.assertEqual(self.hid.status()['reports_sent'], 1)
        self.hid.cancel_sequence()
        result = current.result(timeout=1)
        self.assertEqual(result.status, 'cancelled')
        self.assertEqual([report['pressed'] for report in result.reports], [True, False])
        self.assertEqual(result.release_errors, [])
        self.assertTrue(self.hid.submit_sequence([{'keyboard': 'e'}], jitter=False).result(timeout=1).ok)

    def test_click_and_key_wait_for_the_desktop_cursor(self):
        """클릭·키 입력이 노트북 실제 커서 확인을 기다린 뒤에만 나가는지 검증한다."""
        before = 0
        for action, expected_channel in (({'click': 1}, 'absolute mouse'), ({'keyboard': 'e'}, 'keyboard')):
            with self.subTest(action=action):
                waiting = threading.Event()
                allow = threading.Event()
                seen = []

                # 요청 좌표를 기록하고 allow 가 설정될 때까지 커서 확인을 붙잡는다.
                def verify(x, y):
                    seen.append((x, y))
                    waiting.set()
                    return allow.wait(2), 'cursor probe'

                self.hid.cursor_check = verify
                job = self.hid.submit_sequence([{'goto': {'x': 100, 'y': 200}}, {'wait': 1}, action], jitter=False)
                try:
                    self.assertTrue(waiting.wait(2))
                    deadline = time.monotonic() + .25
                    while self.hid.status()['reports_sent'] <= before and time.monotonic() < deadline:
                        time.sleep(.01)
                    self.assertEqual(self.hid.status()['reports_sent'], before + 1)
                    self.assertFalse(job.done())
                finally:
                    allow.set()
                    result = job.result(timeout=3)
                self.assertTrue(result.ok, result.error)
                self.assertEqual(seen, [(100, 200)])
                self.assertEqual(result.reports[1]['channel'], expected_channel)
                self.assertGreaterEqual(result.step_timings[2]['cursor_confirm_and_settle_ms'], 39)
                before += len(result.reports)

    def test_unconfirmed_cursor_never_sends_the_dependent_input(self):
        """커서 위치가 확인되지 않으면 뒤따르는 입력을 보내지 않고 cursor_unconfirmed 로 끝나는지 검증한다."""
        self.hid.cursor_check = lambda x, y: (False, 'observed cursor at (50,60)')
        job = self.hid.submit_sequence([{'goto': {'x': 100, 'y': 200}}, {'wait': 1}, {'keyboard': 'e'}])
        result = job.result(timeout=3)
        self.assertEqual(result.status, 'cursor_unconfirmed')
        self.assertIn('observed cursor at (50,60)', result.error)
        self.assertEqual(result.failed_step, 2)
        self.assertEqual([(r['channel'], r['pressed']) for r in result.reports], [('absolute mouse', False)])
