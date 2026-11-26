"""패킷 캡처와 Bluetooth(HID) 서비스의 백그라운드 생명주기입니다. 결과는 이벤트 큐로 UI 에 넘깁니다.

계층: 외부 수신(캡처) + HID 서비스 관리. ui.Application 이 만들고 버튼에서 부릅니다.
- CaptureService: tshark 를 돌리는 'packet ingress' 스레드가 Packet 을 packet_input.PacketInterpretation 의 큐에 넣습니다.
- BluetoothService: 전용 스레드가 명령 큐('start'|'stop'|'quit')를 받아 native_hid.NativeHidController(C++ pi_hid 프로세스)를 켜고 끕니다.
Tk 는 메인 스레드에서만 만질 수 있으므로, 작업 스레드는 UI 를 직접 건드리지 않고 events 큐에 (종류, 값) 을 넣기만 합니다.
"""
import ipaddress
import threading
import queue
from packet_monitor_core import capture_packets, interfaces
from .packet_input import PacketInterpretation


class CaptureControl:
    """CaptureControl 은 캡처 한 번의 중지 신호와 tshark 프로세스 핸들을 묶습니다.
    stop 이 프로세스 시작(attach)보다 먼저 불릴 수 있어, 두 순서 모두에서 tshark 가 확실히 종료되도록 락으로 함께 다룹니다.
    """

    def __init__(self):
        """__init__ 은 중지 이벤트·프로세스 자리·락을 만듭니다.
        stopped 는 여러 스레드(Tk·ingress·해석)가 읽으므로 threading.Event 로 둡니다.
        """
        self.stopped = threading.Event()
        self.process = None
        self.lock = threading.Lock()

    def attach(self, process):
        """attach 는 capture_packets 가 띄운 tshark 프로세스를 등록합니다(ingress 스레드에서 호출).
        이미 stop 이 불린 뒤라면 그 자리에서 종료해, 중지 요청이 프로세스 시작과 엇갈려 tshark 가 남는 일을 막습니다.
        """
        with self.lock:
            self.process = process
            if self.stopped.is_set() and process.poll() is None:
                process.terminate()

    def stop(self):
        """stop 은 중지 신호를 세우고 실행 중인 tshark 를 종료합니다.
        tshark 를 끝내야 표준출력 읽기가 끝나 ingress 스레드가 큐에 끝 표시(None)를 넣고 해석 스레드도 끝납니다.
        Tk 스레드(캡처 중지)와 해석 스레드(해석 오류) 양쪽에서 불릴 수 있습니다.
        """
        with self.lock:
            self.stopped.set()
            if self.process and self.process.poll() is None:
                self.process.terminate()


class CaptureService:
    """CaptureService 는 어댑터 목록 조회와 캡처 시작·중지를 맡습니다.
    캡처마다 generation 을 1씩 올려, UI 가 이전 캡처의 늦은 이벤트를 버릴 수 있게 합니다(ui.poll 이 비교).
    control 은 캡처 중이면 CaptureControl, 아니면 None 이며 None 으로 되돌리는 것은 UI 가 capture_end 를 받았을 때입니다.
    """

    def __init__(self, events):
        """__init__ 은 이벤트 큐와 패킷 해석기를 준비합니다.
        해석기는 캡처 사이에 유지되어, 캡처를 멈춘 뒤에도 마지막 50개 패킷을 저장할 수 있습니다.
        """
        self.events = events
        self.control = None
        self.generation = 0
        self.interpretation = PacketInterpretation(events)

    def adapters(self):
        """adapters 는 별도 스레드에서 tshark -D 로 캡처 어댑터 목록을 조회해 ('adapters', 목록) 이벤트로 보냅니다.
        조회가 최대 20초 걸릴 수 있어 Tk 스레드에서 직접 부르면 화면이 멈춥니다.
        """
        def worker():
            """worker 는 어댑터 조회 스레드 본문입니다.
            실패도 예외로 스레드를 죽이지 않고 로그 이벤트로 UI 에 보여 줍니다.
            """
            try:
                self.events.put(('adapters', interfaces()))
            except Exception as error:
                self.events.put(('log', f'어댑터 오류: {error}'))
        threading.Thread(target=worker,daemon=True).start()

    def start(self, adapter, server):
        """start 는 adapter 에서 tshark 캡처를 시작하고 패킷을 해석 스레드로 흘려보내는 ingress 스레드를 띄웁니다.
        이전 캡처가 완전히 끝나기(capture_end) 전에 새로 시작하면 두 tshark 가 겹치므로 ValueError 로 막습니다.
        server 는 선택 IPv4 문자열이며, 틀린 형식이면 ipaddress 가 ValueError 를 냅니다.
        """
        if self.control is not None:
            raise ValueError('기존 캡처를 먼저 중지하세요.')
        if server:
            ipaddress.IPv4Address(server)
        self.generation += 1
        generation = self.generation
        control = self.control = CaptureControl()
        inbox = self.interpretation.begin(generation, server, control)

        def worker():
            """worker 는 'packet ingress' 스레드 본문으로, tshark 출력 패킷을 해석 큐에 넣습니다.
            큐가 차면 put 이 막혀 tshark 읽기가 늦춰지는 역압이 됩니다.
            어떤 경로로 끝나든 끝 표시 None 을 넣어 해석 스레드가 capture_end 를 보내게 합니다.
            """
            try:
                for packet in capture_packets(adapter,server,control):
                    if control.stopped.is_set():
                        break
                    inbox.put(packet)
            except Exception as error:
                self.events.put(('log',f'캡처 오류: {error}'))
            finally:
                inbox.put(None)
        threading.Thread(target=worker, name='packet ingress', daemon=True).start()

    def stop(self):
        """stop 은 진행 중인 캡처에 중지를 요청합니다.
        control 은 여기서 비우지 않습니다. 해석 스레드가 남은 패킷을 끝내고 capture_end 를 보낸 뒤 UI 가 비워야 새 캡처와 겹치지 않습니다.
        """
        if self.control:
            self.control.stop()

    def save_recent_packets(self, directory):
        """save_recent_packets 는 해석기가 보관한 최근 원본 패킷을 저장하고 (경로, 개수) 를 돌려줍니다.
        UI 가 해석기 내부를 몰라도 되게 하는 위임입니다.
        """
        return self.interpretation.save_recent_packets(directory)


class BluetoothService:
    """BluetoothService 는 전용 스레드에서 C++ HID 프로세스의 시작·중지·상태 조회를 처리합니다.
    프로세스 시작·종료는 최대 수십 초 걸릴 수 있어 Tk 스레드에서 하면 화면이 멈추므로 명령 큐로 넘깁니다.
    hid 는 처음 'start' 때 만들어 이후 재사용하며, DecisionRuntime·Hunter 가 이 hid 로 시퀀스를 제출합니다.
    cursor_check 는 UI 가 생성 직후 ScreenFeed.confirm_cursor 로 채우며, hid 를 만들 때 한 번 읽힙니다.
    """

    def __init__(self, events):
        """__init__ 은 명령 큐를 만들고 작업 스레드를 바로 띄웁니다.
        스레드는 앱이 사는 동안 계속 돌며 'quit' 명령에서만 끝납니다(daemon 이라 프로세스 종료를 막지 않음).
        """
        self.events = events
        self.hid = None
        self.cursor_check = None
        self.commands = queue.Queue()
        threading.Thread(target=self.worker,daemon=True).start()

    def worker(self):
        """worker 는 명령을 처리하고 0.5초마다 BLE 상태를 ('ble', status) 이벤트로 보냅니다.
        명령이 없어도 주기적으로 상태를 보내야 UI·Hunter 가 키보드·마우스 구독 변화를 알 수 있습니다.
        'quit' 은 HID 를 멈춘 뒤 ('ble_closed', None) 을 보내 UI 가 창 닫기를 마무리하게 합니다(오류가 나도 보냄).
        """
        while True:
            try:
                # 0.5초 타임아웃: 명령 대기와 상태 폴링 주기를 겸한다.
                command = self.commands.get(timeout=0.5)
            except queue.Empty:
                command = None
            try:
                if command == 'start':
                    if self.hid is None:
                        # native_hid 는 첫 연결 때만 불러온다. 블루투스를 쓰지 않는 실행에서는 불러오지 않으려는 것으로 보인다.
                        from .native_hid import NativeHidController
                        self.hid = NativeHidController(log=lambda line: self.events.put(('log', line)),
                                                       cursor_check=self.cursor_check)
                    # 프로세스가 죽어 있으면 정리(stop) 후 다시 띄운다. 이미 실행 중이면 그대로 둔다.
                    if not self.hid.status().get('running'):
                        self.hid.stop()
                        self.hid.start()
                    self.events.put(('log','BLE 광고 시작: 노트북에서 Pi5-ABS-HID를 페어링하세요.'))
                elif command in ('stop','quit'):
                    if self.hid:
                        self.hid.stop()
                    self.events.put(('ble',{}))
                    if command == 'quit':
                        self.events.put(('ble_closed',None))
                        return
                if self.hid:
                    self.events.put(('ble',self.hid.status()))
            except Exception as error:
                # 상태를 빈 dict 로 알려 UI·Hunter 가 연결이 없는 것으로 보게 한다.
                self.events.put(('ble',{}))
                self.events.put(('log',f'BLE 오류: {error}'))
                if command == 'quit':
                    self.events.put(('ble_closed',None))
                    return
