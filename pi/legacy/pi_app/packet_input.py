"""원본 TCP 패킷을 해석하고, 최근 원본을 보관하고, 해석한 패킷 이벤트를 UI 큐로 보냅니다.

계층: 해석·판단(패킷 해석기). 외부 수신 계층인 services.CaptureService 가 tshark 로 받은 Packet 을 begin 이 돌려준 큐에 넣고,
이 모듈의 전용 스레드가 packet_monitor_core.MonitorDecoder 로 TCP 재조립·디코딩을 해서 events 큐에
('record'|'connection_end'|'log'|'capture_end', …) 를 넣습니다. events 는 ui.Application.poll(Tk 스레드)이 꺼내
DecisionRuntime.apply_record 로 넘깁니다.
모든 이벤트에 캡처 generation 을 붙여, 이전 캡처의 늦은 이벤트가 새 캡처 상태를 바꾸지 못하게 합니다.
"""
import json
import queue
import threading
import time
from collections import deque
from datetime import datetime

from packet_monitor_core import MonitorDecoder, local_time


class PacketInterpretation:
    """PacketInterpretation 은 캡처 한 번마다 해석 스레드를 띄우고 최근 원본 패킷 50개를 보관합니다.
    해석을 캡처 스레드와 분리해 tshark 읽기가 디코딩에 막히지 않게 하고, "현재 패킷저장"이 디코더가 못 푼 원본까지 저장하게 합니다.
    _recent·_generation 은 해석 스레드와 Tk 스레드(save_recent_packets)가 함께 쓰므로 _lock 으로 보호합니다.
    """

    def __init__(self, events):
        """__init__ 은 이벤트 큐와 최근 패킷 보관소를 준비합니다.
        보관 개수 50 은 README 의 "현재 패킷저장" 계약(최근 TCP 패킷 최대 50개)입니다.
        """
        self.events = events
        self._recent = deque(maxlen=50)
        self._lock = threading.Lock()
        self._generation = None

    def begin(self, generation, server, control):
        """begin 은 새 캡처의 해석 스레드를 띄우고, 캡처 스레드가 Packet 을 넣을 입력 큐를 돌려줍니다.
        큐 크기를 4,096 으로 제한해 해석이 밀리면 put 이 막히면서 캡처 쪽에 역압이 걸리게 합니다(메모리 무한 증가 방지).
        큐 끝 표시는 None 이며, 캡처 스레드가 끝날 때 넣습니다. 새 캡처는 최근 패킷 보관을 비웁니다.
        """
        inbox = queue.Queue(maxsize=4096)
        with self._lock:
            self._generation = generation
            self._recent.clear()
        thread = threading.Thread(target=self._interpret, args=(inbox, generation, server, control),
                                  name='packet interpretation', daemon=True)
        thread.start()
        return inbox

    def _interpret(self, inbox, generation, server, control):
        """_interpret 은 해석 스레드 본문으로, 입력 큐의 패킷을 원래 TCP 순서대로 디코더에 넣습니다.
        패킷 순서를 지켜야 TCP 재조립이 맞으므로 스레드 하나가 순서대로 처리합니다.
        디코딩 예외가 나면 캡처를 멈추되, 끝 표시(None)까지 큐를 비워 캡처 스레드의 put 이 막혀 남지 않게 합니다.
        끝나면 반드시 ('capture_end', generation) 을 보내 UI 가 캡처 상태를 정리하게 합니다.
        """
        def publish(record):
            """publish 는 디코더가 만든 레코드 하나를 이벤트 큐로 보냅니다(해석 스레드에서 호출됨).
            전투 진입 후보에는 캡처 시각을 monotonic 시계로 옮긴 값을 붙여, 전투 와치독(진입 후 16초, battle_camera)이 큐 지연만큼 늦게 시작하지 않게 합니다.
            값은 state.CharacterState 가 battle_entered_monotonic 으로 씁니다.
            """
            if (record.get('decoded') or {}).get('kind') == 'battle_entry_candidate':
                # 패킷 캡처 시각(unix_s)부터 지금까지 걸린 시간만큼 현재 monotonic 에서 빼 캡처 시점의 monotonic 값을 추정한다.
                age = max(0, time.time() - record['unix_s'])
                record['captured_monotonic'] = time.monotonic() - age
            self.events.put(('record', (generation, record)))

        decoder = MonitorDecoder(server, 'pi-live', publish, live=True)
        failed = False
        while (packet := inbox.get()) is not None:
            if failed:
                continue  # 실패 뒤에도 끝 표시까지 큐를 순서대로 비운다(캡처 스레드가 꽉 찬 큐에서 멈추지 않게).
            with self._lock:
                # 새 캡처가 이미 시작됐으면(이전 스레드가 늦게 남은 경우) 새 보관소에 옛 패킷을 섞지 않는다.
                if generation == self._generation:
                    self._recent.append(packet)
            try:
                decoder.feed(packet)
                # TCP flags 비트 0x01=FIN, 0x04=RST. 게임 서버(포트 8000)가 연결을 닫으면 UI 가 자동 입력을 멈추게 알린다.
                if packet.sport == 8000 and packet.flags & 5:
                    peer = (packet.src, packet.sport, packet.dst, packet.dport)
                    self.events.put(('connection_end', (generation, peer)))
            except Exception as error:
                # 디코더 상태가 깨졌을 수 있어 이후 패킷은 해석하지 않고 캡처를 멈춘다.
                self.events.put(('log', f'패킷 해석 오류 · {error}'))
                failed = True
                control.stop()
        try:
            # 끝까지 오지 않은 메시지를 unknown 레코드로 흘려보낸다.
            decoder.finish()
        finally:
            self.events.put(('capture_end', generation))

    def save_recent_packets(self, directory):
        """save_recent_packets 는 보관 중인 최근 원본 패킷을 directory 아래 새 JSONL 파일로 저장하고 (경로, 개수) 를 돌려줍니다.
        디코더 처리 전 원본(HEX)을 남겨, 해석되지 않은 패킷도 나중에 오프라인으로 분석할 수 있게 합니다.
        임시 파일에 다 쓴 뒤 이름을 바꿔, 중간에 실패해도 반쯤 쓴 .jsonl 이 남지 않게 합니다. Tk 스레드에서 호출됩니다.
        """
        with self._lock:
            packets = list(self._recent)
        if not packets:
            raise ValueError('저장할 패킷이 없습니다. 패킷 캡처를 먼저 시작하세요.')
        directory.mkdir(parents=True, exist_ok=True)
        # 마이크로초까지 넣어 연속 저장해도 파일명이 겹치지 않게 한다.
        stamp = datetime.now().strftime('%Y%m%d_%H%M%S_%f')
        path = directory / f'packets_{stamp}.jsonl'
        temporary = path.with_suffix('.tmp')
        try:
            # 'x' 모드: 같은 이름의 임시 파일이 이미 있으면 덮어쓰지 않고 실패한다.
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
            # 성공했으면 이미 이름이 바뀌어 없는 파일이고, 실패했으면 남은 임시 파일을 지운다.
            temporary.unlink(missing_ok=True)
        return path, len(packets)
