"""HidSequenceEngine(hid_sequence.py)의 HID 리포트 계약을 검증하는 테스트.

계층: 도구·테스트. BLE 전송 대신 리포트를 목록에 모으는 가짜 송신 함수와 즉시 반환하는 sleeper 를 넣어
리포트 바이트·대기 시간·취소·실패 시 해제 동작을 확인한다. 화면은 1920x1080 절대좌표 기준이다.
"""
import unittest
from threading import Event
from hid_sequence import HidSequenceEngine


class HidContractTests(unittest.TestCase):
    """HidSequenceEngine 의 리포트·대기·취소·실패 계약 테스트 묶음."""
    # 보낸 마우스 리포트를 self.reports 에 모으는 1920x1080 엔진을 만든다.
    def engine(self,mouse=None,sleeper=None):
        self.reports=[]
        # 리포트를 기록하고 항상 수락한다.
        def send(report): self.reports.append(report); return True
        return HidSequenceEngine(1920,1080,lambda r:True,mouse or send,sleeper=sleeper or (lambda s:None))

    def test_right_click_and_neutral_release(self):
        """goto·wait·click 이 절대좌표 이동·버튼 누름·중립 해제 3개 리포트와 정해진 대기로 나가는지 검증한다."""
        waits = []
        engine=self.engine(sleeper=waits.append)
        result=engine.run([{'goto':{'x':1919,'y':1079}},{'wait':80},{'click':1}],seed=1)
        self.assertTrue(result.ok)
        self.assertEqual(self.reports[0],bytes.fromhex('00ff7fff7f'))
        self.assertEqual(self.reports[1][0],2)
        self.assertEqual(self.reports[-1][0],0)
        self.assertEqual(len(self.reports),3)
        self.assertTrue(80.8<=result.waits[0]['actual_ms']<=88)
        self.assertEqual(waits[1:],[.12,.035])
        self.assertEqual([report['pressed'] for report in result.reports],[False,True,False])
        self.assertTrue(all(report['accepted'] for report in result.reports))

    def test_entire_sequence_validated_before_input(self):
        """잘못된 시퀀스(goto 뒤 wait 없는 click)는 리포트를 하나도 보내기 전에 거부되는지 검증한다."""
        engine=self.engine()
        result=engine.run([{'goto':{'x':30,'y':40}},{'click':1}])
        self.assertFalse(result.ok); self.assertFalse(self.reports)

    def test_battle_waits_use_exact_requested_intervals(self):
        """jitter=False 이면 요청한 대기 시간이 무작위 가산 없이 그대로 쓰이는지 검증한다."""
        sleeps = []
        engine = self.engine(sleeper=sleeps.append)
        result = engine.run([{'keydown': 'esc'}, {'wait': 65}, {'keyup': 'esc'},
                             {'wait': 100}, {'keydown': 'esc'}, {'wait': 65}, {'keyup': 'esc'}],
                            jitter=False)
        self.assertTrue(result.ok)
        self.assertEqual(sleeps, [.065, .1, .065])
        self.assertEqual([wait['random_factor'] for wait in result.waits], [0, 0, 0])

    def test_cancel_releases_mouse(self):
        """클릭 도중 취소되면 cancelled 로 끝나고 마우스 버튼 해제 리포트가 나가는지 검증한다."""
        engine=self.engine()
        engine._sleeper=lambda seconds: engine.cancel() if seconds == .12 else None
        result=engine.run([{'goto':{'x':10,'y':10}},{'wait':100},{'click':1}])
        self.assertEqual(result.status,'cancelled')
        self.assertEqual([report[0] for report in self.reports],[0,2,0])

    def test_pre_cancelled_worker_never_sends_reports(self):
        """시작 전에 취소된 이벤트로 실행하면 리포트를 하나도 보내지 않는지 검증한다."""
        cancelled = Event()
        cancelled.set()
        result = self.engine().run([{'goto':{'x':30,'y':40}}], cancel_event=cancelled)
        self.assertEqual(result.status,'cancelled')
        self.assertEqual(self.reports,[])

    def test_failure_retries_only_mouse_release(self):
        """송신 실패 시 해당 단계에서 실패로 끝나고 마무리로 마우스 해제만 다시 보내는지 검증한다."""
        attempts = []
        # 처음 두 번과 네 번째만 성공하는 송신 함수.
        def send(report):
            attempts.append(report[0])
            return len(attempts) < 3 or len(attempts) == 4
        result = self.engine(mouse=send).run([{'goto':{'x':30,'y':40}},{'wait':80},{'click':1}])
        self.assertEqual(attempts,[0,2,0,0])
        self.assertEqual(result.status,'failed')
        self.assertEqual(result.failed_step,2)
        self.assertEqual([report['accepted'] for report in result.reports],[True,True,False,True])
        self.assertEqual(result.release_errors,[])

    def test_unsubscribed_mouse_fails(self):
        """마우스 리포트가 구독되지 않아 송신이 거부되면 not subscribed 오류로 실패하는지 검증한다."""
        result=self.engine(mouse=lambda r:False).run([{'goto':{'x':30,'y':40}}])
        self.assertFalse(result.ok); self.assertIn('not subscribed',result.error)


if __name__ == '__main__': unittest.main()
