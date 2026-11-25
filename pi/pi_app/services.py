"""Background capture and Bluetooth lifecycles. Events marshal back to UI."""
import ipaddress
import threading
import queue
from packet_monitor_core import capture_packets, interfaces
from .packet_input import PacketInterpretation


class CaptureControl:
    def __init__(self):
        self.stopped = threading.Event()
        self.process = None
        self.lock = threading.Lock()

    def attach(self, process):
        with self.lock:
            self.process = process
            if self.stopped.is_set() and process.poll() is None:
                process.terminate()

    def stop(self):
        with self.lock:
            self.stopped.set()
            if self.process and self.process.poll() is None:
                self.process.terminate()


class CaptureService:
    def __init__(self, events):
        self.events = events
        self.control = None
        self.generation = 0
        self.interpretation = PacketInterpretation(events)

    def adapters(self):
        def worker():
            try:
                self.events.put(('adapters', interfaces()))
            except Exception as error:
                self.events.put(('log', f'어댑터 오류: {error}'))
        threading.Thread(target=worker,daemon=True).start()

    def start(self, adapter, server):
        if self.control is not None:
            raise ValueError('기존 캡처를 먼저 중지하세요.')
        if server:
            ipaddress.IPv4Address(server)
        self.generation += 1
        generation = self.generation
        control = self.control = CaptureControl()
        inbox = self.interpretation.begin(generation, server, control)

        def worker():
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
        if self.control:
            self.control.stop()

    def save_recent_packets(self, directory):
        return self.interpretation.save_recent_packets(directory)


class BluetoothService:
    def __init__(self, events):
        self.events = events
        self.hid = None
        self.cursor_check = None
        self.commands = queue.Queue()
        threading.Thread(target=self.worker,daemon=True).start()

    def worker(self):
        while True:
            try:
                command = self.commands.get(timeout=0.5)
            except queue.Empty:
                command = None
            try:
                if command == 'start':
                    if self.hid is None:
                        from .native_hid import NativeHidController
                        self.hid = NativeHidController(log=lambda line: self.events.put(('log', line)),
                                                       cursor_check=self.cursor_check)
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
                self.events.put(('ble',{}))
                self.events.put(('log',f'BLE 오류: {error}'))
                if command == 'quit':
                    self.events.put(('ble_closed',None))
                    return
