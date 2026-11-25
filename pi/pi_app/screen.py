"""TCP transport for the demand-driven JPEG stream."""
import select
import socket
import struct
import threading
import time
from concurrent.futures import Future, TimeoutError
from queue import Empty, Full, Queue

from receive_gersang import HEADER, MAGIC, MAX_JPEG, read_exact
from .frame_input import ReceivedFrame

BATTLE_REQUEST_FLAG = 1 << 63
DESKTOP_CONTROL_FLAG = 1 << 62
CURSOR_POSITION = struct.Struct('!Bii')
RECORDING_ID = struct.Struct('!Q')


class ScreenFeed:
    def __init__(self, interpretation, host='10.42.1.1', port=9001):
        self.address = host, port
        self.interpretation = interpretation
        self.stop = threading.Event()
        self.frame_id = 0
        self.cursor_checks = Queue(maxsize=4)
        self.cursor_connected = False

    def confirm_cursor(self, x, y):
        response = Future()
        try:
            self.cursor_checks.put_nowait((x, y, time.monotonic() + .8, response))
            return response.result(timeout=.85)
        except Full:
            return False, '커서 확인 대기열이 가득 참'
        except TimeoutError:
            return False, '노트북 커서 응답 시간 초과' if self.cursor_connected else '노트북 송신기 미연결'

    def check_desktop_cursor(self, conn, request, supported):
        x, y, deadline, response = request
        matched = False
        detail = '송신기가 커서 확인을 지원하지 않음' if not supported else '커서 응답 시간 초과'
        conn.settimeout(.25)
        try:
            while supported and not self.stop.is_set() and time.monotonic() < deadline:
                conn.sendall(b'X')
                valid, actual_x, actual_y = CURSOR_POSITION.unpack(read_exact(conn, CURSOR_POSITION.size))
                matched = bool(valid and abs(x - actual_x) <= 3 and abs(y - actual_y) <= 3)
                detail = f'Windows 실제 커서 ({actual_x},{actual_y})' if valid else 'Windows 커서 위치 조회 실패'
                if matched or not valid:
                    break
                self.stop.wait(.015)
        except (EOFError, OSError) as error:
            detail = f'노트북 커서 응답 수신 실패 · {error}'
            raise
        finally:
            conn.settimeout(3)
            response.set_result((matched, detail))

    def run(self):
        try:
            with socket.create_server(self.address) as listener:
                listener.settimeout(.3)
                while not self.stop.is_set():
                    try:
                        conn, _ = listener.accept()
                    except socket.timeout:
                        continue
                    try:
                        with conn:
                            self.serve(conn)
                    except (EOFError, OSError, ValueError):
                        pass
                    finally:
                        self.cursor_connected = False
                        self.interpretation.disconnected()
        except OSError as error:
            self.interpretation.disconnected(f'영상 수신 시작 실패 · {error}')

    def serve(self, conn):
        conn.settimeout(3)
        conn.sendall(b'P')
        self.cursor_connected = True
        connection = self.interpretation.connected()
        once = None
        due = 0
        negotiated = desktop_control = False
        while not self.stop.is_set():
            if negotiated:
                try:
                    check = self.cursor_checks.get_nowait()
                except Empty:
                    pass
                else:
                    self.check_desktop_cursor(conn, check, desktop_control)
            request = self.interpretation.request()
            rate = request.rate if negotiated else request.rate or 1
            if negotiated and request.recording is not None and time.monotonic() >= request.record_until:
                rate = 10 if request.mode else 0
            if rate == 0 or (rate == 1 and once is request):
                if select.select([conn], [], [], .025)[0]:
                    raise ConnectionError('Unexpected stream or disconnect')
                continue
            if self.stop.wait(max(0, min(.1, due - time.monotonic()))):
                break
            if request is not self.interpretation.request():
                continue
            scheduled_at = due or time.monotonic()
            requested_at = time.monotonic()
            self.frame_id += 1
            interval = 1 / (10 if rate == 1 else rate)
            due = max(due, requested_at - interval / 2) + interval
            command = (b'R' if request.recording is not None and requested_at < request.record_until
                       and desktop_control else b'F')
            request_wall_ns = time.time_ns()
            conn.sendall(command + RECORDING_ID.pack(request.recording) if command == b'R' else command)
            magic, wire_sequence, sender_ns, size = HEADER.unpack(read_exact(conn, HEADER.size))
            desktop_control = bool(wire_sequence & DESKTOP_CONTROL_FLAG)
            negotiated = True
            sequence = wire_sequence & ~(BATTLE_REQUEST_FLAG | DESKTOP_CONTROL_FLAG)
            if size == 0 and magic in (b'NONE', b'FAIL'):
                jpg = None
                detail = '거상 창 없음' if magic == b'NONE' else '화면 캡처 대기'
            else:
                if magic not in (MAGIC, b'DNON') or not 0 < size <= MAX_JPEG:
                    raise ValueError('Invalid frame')
                jpg = read_exact(conn, size)
                detail = '거상 창 없음' if magic == b'DNON' else '화면 수신 중'
                once = request
            timing = {'frame_id': self.frame_id, 'sequence': sequence, 'sender_ns': sender_ns, 'bytes': size,
                      'expected_fps': rate, 'scheduled_at': scheduled_at, 'received_at': time.monotonic(),
                      'request_wall_ns': request_wall_ns, 'received_wall_ns': time.time_ns(),
                      'ready_at': None, 'analyzed_wall_ns': None, 'frame_request': command.decode('ascii')}
            self.interpretation.offer(ReceivedFrame(request, connection, jpg, magic == MAGIC, detail, requested_at, timing))
