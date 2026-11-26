"""CaptureService 의 최근 원시 TCP 세그먼트 스냅샷 저장을 검증하는 테스트.

계층: 도구·테스트. pi_app.services.CaptureService 를 부르고, tshark 캡처(capture_packets)는 가짜 Packet 목록으로 바꾼다.
"""
import json
import queue
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from gersang_pcap_offline_decoder import Packet
from pi_app.services import CaptureService


class PacketSnapshotTests(unittest.TestCase):
    """최근 패킷 스냅샷 저장 테스트 묶음."""
    def test_snapshot_keeps_last_fifty_raw_segments_in_capture_order(self):
        """캡처가 끝난 뒤 최근 50개 원시 세그먼트만 캡처 순서대로 JSONL 하나에 저장되는지 검증한다."""
        events = queue.Queue()
        capture = CaptureService(events)
        packets = [
            Packet('live', n, 1780000000 + n, '192.0.2.1', '192.0.2.2', 8000,
                   12345, 'TCP', n * 2, 10, 0x10, n.to_bytes(2, 'big') if n % 2 else b'')
            for n in range(1, 73)
        ]
        with patch('pi_app.services.capture_packets', return_value=iter(packets)):
            capture.start('eth0', '')
            while True:
                event, value = events.get(timeout=2)
                if event == 'capture_end':
                    self.assertEqual(value, 1)
                    break
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / 'snapshots'
            self.assertFalse(output.exists())
            path, count = capture.save_recent_packets(output)
            rows = [json.loads(line) for line in path.read_text(encoding='utf-8').splitlines()]
            self.assertEqual(count, 50)
            self.assertEqual([row['frame'] for row in rows], list(range(23, 73)))
            self.assertEqual(rows[0]['payload_hex'], '0017')
            self.assertEqual(rows[-1]['payload_len'], 0)
            self.assertEqual(rows[0]['tcp_flags'], 0x10)
            self.assertEqual(list(output.iterdir()), [path])
