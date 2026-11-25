import unittest
from threading import Event
from hid_sequence import HidSequenceEngine


class HidContractTests(unittest.TestCase):
    def engine(self,mouse=None,sleeper=None):
        self.reports=[]
        def send(report): self.reports.append(report); return True
        return HidSequenceEngine(1920,1080,lambda r:True,mouse or send,sleeper=sleeper or (lambda s:None))

    def test_right_click_and_neutral_release(self):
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
        engine=self.engine()
        result=engine.run([{'goto':{'x':30,'y':40}},{'click':1}])
        self.assertFalse(result.ok); self.assertFalse(self.reports)

    def test_battle_waits_use_exact_requested_intervals(self):
        sleeps = []
        engine = self.engine(sleeper=sleeps.append)
        result = engine.run([{'keydown': 'esc'}, {'wait': 65}, {'keyup': 'esc'},
                             {'wait': 100}, {'keydown': 'esc'}, {'wait': 65}, {'keyup': 'esc'}],
                            jitter=False)
        self.assertTrue(result.ok)
        self.assertEqual(sleeps, [.065, .1, .065])
        self.assertEqual([wait['random_factor'] for wait in result.waits], [0, 0, 0])

    def test_cancel_releases_mouse(self):
        engine=self.engine()
        engine._sleeper=lambda seconds: engine.cancel() if seconds == .12 else None
        result=engine.run([{'goto':{'x':10,'y':10}},{'wait':100},{'click':1}])
        self.assertEqual(result.status,'cancelled')
        self.assertEqual([report[0] for report in self.reports],[0,2,0])

    def test_pre_cancelled_worker_never_sends_reports(self):
        cancelled = Event()
        cancelled.set()
        result = self.engine().run([{'goto':{'x':30,'y':40}}], cancel_event=cancelled)
        self.assertEqual(result.status,'cancelled')
        self.assertEqual(self.reports,[])

    def test_failure_retries_only_mouse_release(self):
        attempts = []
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
        result=self.engine(mouse=lambda r:False).run([{'goto':{'x':30,'y':40}}])
        self.assertFalse(result.ok); self.assertIn('not subscribed',result.error)


if __name__ == '__main__': unittest.main()
