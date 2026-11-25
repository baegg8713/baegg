"""Interpret raw TCP, own snapshot retention, and publish decoded packet events."""
import json
import queue
import threading
import time
from collections import deque
from datetime import datetime

from packet_monitor_core import MonitorDecoder, local_time


class PacketInterpretation:
    def __init__(self, events):
        self.events = events
        self._recent = deque(maxlen=50)
        self._lock = threading.Lock()
        self._generation = None

    def begin(self, generation, server, control):
        inbox = queue.Queue(maxsize=4096)
        with self._lock:
            self._generation = generation
            self._recent.clear()
        thread = threading.Thread(target=self._interpret, args=(inbox, generation, server, control),
                                  name='packet interpretation', daemon=True)
        thread.start()
        return inbox

    def _interpret(self, inbox, generation, server, control):
        def publish(record):
            if (record.get('decoded') or {}).get('kind') == 'battle_entry_candidate':
                age = max(0, time.time() - record['unix_s'])
                record['captured_monotonic'] = time.monotonic() - age
            self.events.put(('record', (generation, record)))

        decoder = MonitorDecoder(server, 'pi-live', publish, live=True)
        failed = False
        while (packet := inbox.get()) is not None:
            if failed:
                continue  # Drain the transport in order through its end marker.
            with self._lock:
                if generation == self._generation:
                    self._recent.append(packet)
            try:
                decoder.feed(packet)
                if packet.sport == 8000 and packet.flags & 5:
                    peer = (packet.src, packet.sport, packet.dst, packet.dport)
                    self.events.put(('connection_end', (generation, peer)))
            except Exception as error:
                self.events.put(('log', f'패킷 해석 오류 · {error}'))
                failed = True
                control.stop()
        try:
            decoder.finish()
        finally:
            self.events.put(('capture_end', generation))

    def save_recent_packets(self, directory):
        with self._lock:
            packets = list(self._recent)
        if not packets:
            raise ValueError('저장할 패킷이 없습니다. 패킷 캡처를 먼저 시작하세요.')
        directory.mkdir(parents=True, exist_ok=True)
        stamp = datetime.now().strftime('%Y%m%d_%H%M%S_%f')
        path = directory / f'packets_{stamp}.jsonl'
        temporary = path.with_suffix('.tmp')
        try:
            with temporary.open('x', encoding='utf-8') as output:
                for packet in packets:
                    row = {
                        'schema': 'gersang.raw_tcp/1', 'frame': packet.frame,
                        'time': local_time(packet.time_s), 'unix_s': packet.time_s,
                        'src': packet.src, 'sport': packet.sport, 'dst': packet.dst, 'dport': packet.dport,
                        'protocol': packet.proto,
                        'tcp_seq': packet.seq, 'tcp_ack': packet.ack, 'tcp_flags': packet.flags,
                        'payload_len': len(packet.payload), 'payload_hex': packet.payload.hex(),
                    }
                    output.write(json.dumps(row, ensure_ascii=False) + '\n')
            temporary.replace(path)
        finally:
            temporary.unlink(missing_ok=True)
        return path, len(packets)
