"""노트북 화면 JPEG 를 Pi 가 요청할 때만 받아 오는 TCP 전송 계층입니다(요청 구동 스트림).

계층: 외부 수신. ui.py 가 ScreenFeed(decision.frames) 를 만들어 run 을 daemon 스레드로 돌리고,
HID 쪽(native_hid)은 cursor_check 콜백으로 confirm_cursor 를 부른다.
Pi 가 10.42.1.1:9001 에서 기다리고 노트북 송신기(send_gersang.py)가 접속한다. 받은 프레임은 해석하지 않고
frame_input.FrameInterpretation.offer 로 넘기며, 무엇을 몇 FPS 로 요청할지는 FrameInterpretation.request 를 따른다.

코드에서 읽히는 와이어 형식(바이트 순서 big-endian):
- 접속 직후 Pi → 노트북: b'P' 1바이트(요청 구동 모드 알림으로 보인다).
- 프레임 요청: b'F'(보통) 또는 b'R' + u64 기록 ID(노트북도 같은 프레임을 저장하라는 요청, desktop_control 지원 송신기만).
- 응답 헤더: receive_gersang.HEADER '!4sQQI' = (magic, sequence, sender_ns, size) 다음 size 바이트 JPEG.
  magic: GSC1=거상 창 프레임, DNON=거상 창 없이 바탕화면 프레임, NONE/FAIL=본문 없음(창 없음/캡처 실패).
  sequence 상위 비트가 플래그다(BATTLE_REQUEST_FLAG·DESKTOP_CONTROL_FLAG).
- 커서 확인: Pi → b'X', 노트북 → '!Bii' (valid, x, y) Windows 실제 커서 위치.
"""
import select
import socket
import struct
import threading
import time
from concurrent.futures import Future, TimeoutError
from queue import Empty, Full, Queue

from receive_gersang import HEADER, MAGIC, MAX_JPEG, read_exact
from .frame_input import ReceivedFrame

# BATTLE_REQUEST_FLAG 는 응답 sequence 의 63번 비트 플래그입니다.
# 이 모듈은 값을 해석하지 않고 순수 프레임 번호를 얻으려고 지우기만 한다(송신기 쪽 의미는 이 저장소에서 확인되지 않는다).
BATTLE_REQUEST_FLAG = 1 << 63
# DESKTOP_CONTROL_FLAG 는 응답 sequence 의 62번 비트로, 송신기가 바탕화면 제어(b'R' 기록 요청·b'X' 커서 확인)를 지원함을 알립니다.
# 구버전 송신기에 모르는 명령을 보내 스트림이 깨지지 않도록, 이 비트를 본 뒤에만 R·X 를 쓴다.
DESKTOP_CONTROL_FLAG = 1 << 62
# CURSOR_POSITION 은 커서 확인 응답 형식 (유효 여부 u8, x i32, y i32, big-endian) 입니다.
# x·y 는 Windows 데스크톱 픽셀이라 HID 가 보낸 목표 좌표와 그대로 비교할 수 있다.
CURSOR_POSITION = struct.Struct('!Bii')
# RECORDING_ID 는 b'R' 뒤에 붙는 기록 ID(u64, big-endian)입니다.
# 노트북·Pi 가 같은 rejection_<ID> 폴더 이름을 써야 compare_frames.py 로 두 기록을 대조할 수 있다.
RECORDING_ID = struct.Struct('!Q')


class ScreenFeed:
    """ScreenFeed 는 노트북 송신기 연결을 받아 요청 조건에 맞춰 프레임을 당겨 오고 커서 확인을 중계하는 수신기입니다.

    노트북이 계속 밀어 보내면 Pi 해석이 밀려 지연이 쌓이므로, Pi 가 필요한 때 필요한 속도로만 한 장씩 요청합니다.
    한 번에 연결 하나만 처리한다(run 이 serve 를 직접 부른다).
    """

    def __init__(self, interpretation, host='10.42.1.1', port=9001):
        """__init__ 은 수신 주소와 해석기 참조를 기억하고 커서 확인 큐를 만듭니다.

        host 는 Pi 의 노트북 연결용 주소(README)라, 모든 인터페이스가 아니라 그 주소에만 바인드합니다.
        cursor_checks 는 최대 4개로 묶어, 송신기가 응답하지 않을 때 요청이 끝없이 쌓이지 않게 한다.
        """
        self.address = host, port
        self.interpretation = interpretation
        self.stop = threading.Event()
        # 이 수신기가 보낸 프레임 요청의 누적 번호(진단용, 연결이 바뀌어도 이어진다).
        self.frame_id = 0
        self.cursor_checks = Queue(maxsize=4)
        # 송신기가 연결돼 있는지. 커서 확인 실패 문구를 고르는 데만 쓰는 단순 bool 이라 락을 두지 않는다.
        self.cursor_connected = False

    def confirm_cursor(self, x, y):
        """confirm_cursor 는 Windows 실제 커서가 (x, y) 근처(±3px)에 왔는지 노트북에 물어 (일치 여부, 설명) 을 돌려줍니다.

        BLE 절대좌표 마우스가 보낸 값이 실제로 그 위치에 닿았는지는 Pi 가 알 수 없어, 클릭 전에 노트북에서 확인합니다.
        native_hid 의 별도 스레드에서 불리고 최대 0.85초 막힌다. 실제 질의는 소켓 스레드(serve)가 프레임 사이에 한다.
        """
        response = Future()
        try:
            # 소켓 스레드 쪽 마감(0.8s)을 기다림(0.85s)보다 짧게 두어, 보통은 소켓 스레드가 먼저 결과를 채운다.
            self.cursor_checks.put_nowait((x, y, time.monotonic() + .8, response))
            return response.result(timeout=.85)
        except Full:
            return False, '커서 확인 대기열이 가득 참'
        except TimeoutError:
            return False, '노트북 커서 응답 시간 초과' if self.cursor_connected else '노트북 송신기 미연결'

    def check_desktop_cursor(self, conn, request, supported):
        """check_desktop_cursor 는 소켓 스레드에서 커서 위치를 마감까지 반복 질의하고 결과를 Future 에 채웁니다.

        마우스 이동 보고 직후에는 Windows 커서가 아직 따라오지 않았을 수 있어, 15ms 간격으로 맞을 때까지 다시 묻습니다.
        supported 가 False(구버전 송신기)면 묻지 않고 바로 실패를 돌려준다. 소켓 오류는 결과를 채운 뒤 다시 던져 연결을 끊는다.
        """
        x, y, deadline, response = request
        matched = False
        detail = '송신기가 커서 확인을 지원하지 않음' if not supported else '커서 응답 시간 초과'
        # 커서 응답은 짧아야 하므로 프레임용 3초 대신 0.25초 타임아웃으로 묻는다.
        conn.settimeout(.25)
        try:
            while supported and not self.stop.is_set() and time.monotonic() < deadline:
                conn.sendall(b'X')
                valid, actual_x, actual_y = CURSOR_POSITION.unpack(read_exact(conn, CURSOR_POSITION.size))
                # 허용 오차 ±3px(데스크톱 px). 좌표 반올림 정도의 차이는 일치로 보려는 값으로 보인다.
                matched = bool(valid and abs(x - actual_x) <= 3 and abs(y - actual_y) <= 3)
                detail = f'Windows 실제 커서 ({actual_x},{actual_y})' if valid else 'Windows 커서 위치 조회 실패'
                # 위치 조회 자체가 실패하면 다시 물어도 같을 것으로 보고 멈춘다.
                if matched or not valid:
                    break
                self.stop.wait(.015)
        except (EOFError, OSError) as error:
            detail = f'노트북 커서 응답 수신 실패 · {error}'
            raise
        finally:
            # 예외가 나도 confirm_cursor 쪽이 타임아웃까지 기다리지 않도록 결과는 반드시 채운다.
            conn.settimeout(3)
            response.set_result((matched, detail))

    def run(self):
        """run 은 수신 스레드 본체로, 연결을 받아 serve 하고 끊기면 다시 기다리기를 stop 까지 반복합니다.

        송신기 재시작·네트워크 끊김이 앱 재시작 없이 회복되게 하려고, 연결 하나의 오류는 삼키고 다음 연결을 받습니다.
        listen 자체가 실패하면(주소 없음 등) 상태 문구로 알리고 스레드를 끝낸다.
        """
        try:
            with socket.create_server(self.address) as listener:
                # accept 를 0.3초마다 풀어 stop 을 확인한다.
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
                        # 끊김·타임아웃·잘못된 헤더는 이 연결만 버리고 다음 연결을 기다린다.
                        pass
                    finally:
                        self.cursor_connected = False
                        self.interpretation.disconnected()
        except OSError as error:
            self.interpretation.disconnected(f'영상 수신 시작 실패 · {error}')

    def serve(self, conn):
        """serve 는 연결 하나에서 요청 조건에 맞춰 프레임을 한 장씩 요청·수신하고, 사이사이 커서 확인을 처리합니다.

        요청·응답이 한 소켓에서 번갈아 오가므로 커서 확인도 프레임 사이에 끼워 넣어야 바이트가 섞이지 않습니다.
        첫 응답을 받기 전(negotiated=False)에는 송신기 기능을 모르므로 R·X 를 보내지 않고, rate 0 이어도 한 장은 받아 플래그를 확인한다.
        """
        conn.settimeout(3)
        conn.sendall(b'P')
        self.cursor_connected = True
        connection = self.interpretation.connected()
        # once: 한 장(rate 1) 요청을 이미 받은 FrameRequest 객체. 같은 요청에 두 장째를 보내지 않게 한다.
        once = None
        # due: 다음 프레임을 요청할 monotonic 시각.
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
            # 기록 구간이 끝났는데 Tk 스레드가 아직 조건을 안 바꿨으면, 기록용 FPS 대신 전투 판독(10 FPS) 또는 쉼으로 내린다.
            if negotiated and request.recording is not None and time.monotonic() >= request.record_until:
                rate = 10 if request.mode else 0
            if rate == 0 or (rate == 1 and once is request):
                # 요청하지 않는 동안 송신기가 보내는 것은 없어야 한다. 읽을 것이 생기면 끊김(EOF)이거나 프로토콜 위반이다.
                if select.select([conn], [], [], .025)[0]:
                    raise ConnectionError('Unexpected stream or disconnect')
                continue
            # 다음 요청 시각까지 최대 0.1초 단위로 기다려, 그 사이 조건 변경·커서 확인에 빨리 반응한다.
            if self.stop.wait(max(0, min(.1, due - time.monotonic()))):
                break
            # 기다리는 동안 요청이 바뀌었으면 새 조건으로 처음부터 다시 판단한다.
            if request is not self.interpretation.request():
                continue
            scheduled_at = due or time.monotonic()
            requested_at = time.monotonic()
            self.frame_id += 1
            # 한 장 요청(rate 1)은 10 FPS 간격으로 잡는다.
            interval = 1 / (10 if rate == 1 else rate)
            # 늦어진 만큼 따라잡되 최대 반 간격만 당겨, 지연 뒤 요청이 몰려 나가지 않게 한다.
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
                # 알 수 없는 magic·크기는 스트림 동기가 깨진 것이라 연결을 끊는다(run 이 ValueError 를 받는다).
                if magic not in (MAGIC, b'DNON') or not 0 < size <= MAX_JPEG:
                    raise ValueError('Invalid frame')
                jpg = read_exact(conn, size)
                detail = '거상 창 없음' if magic == b'DNON' else '화면 수신 중'
                # 본문이 온 경우에만 한 장 요청이 채워진 것으로 본다. NONE/FAIL 이면 다음 주기에 다시 요청한다.
                once = request
            # timing 의 *_at 은 monotonic 초, *_ns 는 벽시계 ns(노트북 기록과 대조용)다. ready_at 등은 해석 스레드가 채운다.
            timing = {'frame_id': self.frame_id, 'sequence': sequence, 'sender_ns': sender_ns, 'bytes': size,
                      'expected_fps': rate, 'scheduled_at': scheduled_at, 'received_at': time.monotonic(),
                      'request_wall_ns': request_wall_ns, 'received_wall_ns': time.time_ns(),
                      'ready_at': None, 'analyzed_wall_ns': None, 'frame_request': command.decode('ascii')}
            self.interpretation.offer(ReceivedFrame(request, connection, jpg, magic == MAGIC, detail, requested_at, timing))
