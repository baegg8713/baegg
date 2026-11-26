"""C++ HID 실행기(native/pi_hid)와의 IPC 클라이언트이자 데스크톱 커서 확인 중계기입니다.

계층: HID(파이썬 쪽 경계). 실제 BLE 전송과 시퀀스 실행 타이밍은 C++ 프로세스가 맡고,
이 모듈은 자식 프로세스를 띄워 stdin/stdout 의 한 줄 JSON 으로 명령·결과를 주고받는다.
호출 관계: pi_app/services.py 의 BluetoothService 가 NativeHidController 를 만들고 start/stop/status 를,
decision.py·hunting.py 등이 submit_sequence/cancel_sequence 를 부른다. run_pi_app.py 가 앱 시작 직후
reserve_input_cpu 를 부른다. C++ 가 goto 뒤 커서 확인(cursor_check)을 요청하면 주입받은
cursor_check 함수(pi_app/screen.py 의 confirm_cursor: 노트북 송신기에 커서 위치를 묻는다)로 답한다.

IPC 메시지(한 줄 JSON):
- 보냄: submit{id, jitter, seed, steps, verify_cursor} · cancel · status · cursor_result{id, step, confirmed, detail} · shutdown
- 받음: ready{status} · status{status} · result{id, SequenceResult 필드} · cursor_check{id, step, x, y} · error{error}
stderr 는 진단 로그로 한 줄씩 log 에 넘긴다.
"""
import json
import os
import subprocess
import threading
import time
from concurrent.futures import Future
from dataclasses import fields
from itertools import count
from pathlib import Path

from hid_sequence import SequenceResult, validate_sequence


# RESULT_FIELDS 는 SequenceResult 의 필드 이름 집합입니다.
# C++ 결과 JSON 에는 SequenceResult 에 없는 키가 섞일 수 있어, 이 집합으로 걸러야 생성자가 TypeError 를 내지 않는다.
RESULT_FIELDS = {field.name for field in fields(SequenceResult)}


def reserve_input_cpu():
    """reserve_input_cpu 는 HID 입력용 CPU 하나를 정해 이 파이썬 프로세스가 그 CPU 를 쓰지 않게 합니다.

    앱 스레드(Tk·영상 판독 등)가 같은 코어를 차지하면 C++ HID 스레드의 입력 타이밍이 흔들리므로,
    스레드를 만들기 전에(affinity 가 이후 스레드에 상속되도록) 불러야 한다.
    PI_HID_CPU(없으면 쓸 수 있는 CPU 중 가장 큰 번호)를 골라 환경 변수에 다시 적고, start 가 --cpu 로 넘긴다.
    CPU 가 하나뿐이면 제외하지 않는다. affinity API 가 없는 OS 에서는 아무것도 하지 않는다.
    """
    if not hasattr(os, 'sched_getaffinity'):
        return
    available = os.sched_getaffinity(0)
    chosen = int(os.environ.get('PI_HID_CPU', max(available)))
    if chosen not in available:
        raise ValueError(f'PI_HID_CPU={chosen} is outside the app CPU mask {sorted(available)}')
    os.environ['PI_HID_CPU'] = str(chosen)
    if len(available) > 1:
        os.sched_setaffinity(0, available - {chosen})


class NativeHidController:
    """NativeHidController 는 C++ HID 자식 프로세스를 관리하고 시퀀스를 제출하는 클라이언트입니다.

    BLE 전송·타이밍은 GIL·GC 영향을 받지 않는 C++ 에 맡기고, 파이썬은 검증·IPC 만 하려고 분리했다.
    동시에 한 시퀀스만 대기 중일 수 있다(_pending 이 비어 있지 않으면 'busy').
    스레드: 'HID IPC replies'(stdout 읽기), 'HID diagnostics'(stderr 읽기), 커서 확인마다 임시 스레드 하나.
    _lock 은 _process·_status·_pending 과 stdin 쓰기를 보호한다.
    """
    def __init__(self, path=None, *, log=print, simulate=False, cursor_check=None):
        """__init__ 은 실행 파일 경로와 콜백을 정합니다(프로세스는 start 에서 띄운다).

        경로 우선순위: 인자 → PI_HID_BINARY → <pi>/native/build/pi_hid(start_pi.sh 의 빌드 위치).
        simulate 면 C++ 가 BLE 대신 모의 전송을 쓴다. cursor_check(x, y) → (confirmed, detail) 이 있으면
        goto 뒤 입력 전에 커서 위치를 확인하게 한다(verify_cursor).
        """
        self.path = Path(path or os.environ.get('PI_HID_BINARY') or
                         Path(__file__).resolve().parents[1] / 'native' / 'build' / 'pi_hid')
        self.log = log
        self.simulate = simulate
        self.cursor_check = cursor_check
        self._lock = threading.Lock()
        self._process = None
        self._ready = None
        self._status = {}
        self._pending = {}
        self._ids = count(1)

    def start(self, timeout=30):
        """start 는 C++ 프로세스를 띄우고 'ready' 메시지를 받을 때까지 기다립니다.

        BLE 등록이 끝나기 전에 제출하면 입력이 사라지므로 ready 까지 블록한다(기본 30초).
        시간 초과·시작 오류면 stop 으로 프로세스를 정리한 뒤 예외를 다시 낸다. 이미 실행 중이면 RuntimeError.
        """
        if not self.path.is_file():
            raise RuntimeError(f'C++ HID 실행 파일 없음 · {self.path} · start_pi.sh로 빌드하세요.')
        args = [str(self.path)]
        if self.simulate:
            args.append('--simulate')
        if 'PI_HID_CPU' in os.environ:
            args.extend(('--cpu', os.environ['PI_HID_CPU']))
        if 'PI_HID_ADAPTER' in os.environ:
            args.extend(('--adapter', os.environ['PI_HID_ADAPTER']))
        with self._lock:
            if self._process is not None:
                raise RuntimeError('C++ HID가 이미 실행 중입니다.')
            # bufsize=1 + text: 줄 단위 버퍼링이라 한 줄 JSON 이 바로 전달된다.
            process = self._process = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                                       stderr=subprocess.PIPE, text=True, encoding='utf-8', bufsize=1)
            ready = self._ready = Future()
        # 두 읽기 스레드는 이번 process·ready 를 인자로 받아, 재시작 뒤 옛 스레드가 새 상태를 건드리지 않게 한다.
        threading.Thread(target=self._receive, args=(process, ready), name='HID IPC replies', daemon=True).start()
        threading.Thread(target=self._read_diagnostics, args=(process,), name='HID diagnostics', daemon=True).start()
        try:
            ready.result(timeout)
        except Exception:
            self.stop()
            raise

    def _read_diagnostics(self, process):
        """_read_diagnostics 는 C++ 의 stderr 를 한 줄씩 log 로 넘깁니다('HID diagnostics' 스레드).

        stderr 를 읽지 않으면 파이프 버퍼가 차서 C++ 프로세스가 쓰기에서 멈춘다.
        """
        with process.stderr as stream:
            for line in stream:
                self.log(line.rstrip())

    def _receive(self, process, ready):
        """_receive 는 C++ 의 stdout JSON 을 한 줄씩 읽어 종류별로 처리합니다('HID IPC replies' 스레드).

        결과를 기다리는 Future 를 여기서 완료하므로, 이 스레드가 끝나면 남은 Future 를 모두 'failed' 로 끝내
        호출자가 영원히 기다리지 않게 한다.
        파싱 오류 한 줄로도 루프 전체가 끝난다(아래 except). 그 뒤로는 프로세스가 살아 있어도 응답을 받지 못한다.
        """
        try:
            with process.stdout as stream:
                for line in stream:
                    event = json.loads(line)
                    kind = event['type']
                    if kind in ('ready', 'status'):
                        # 재시작으로 _process 가 바뀌었으면 옛 프로세스의 상태로 덮어쓰지 않는다.
                        with self._lock:
                            if self._process is process:
                                self._status = event['status']
                        if kind == 'ready' and not ready.done():
                            ready.set_result(None)
                    elif kind == 'result':
                        with self._lock:
                            pending = self._pending.pop(event['id'], None)
                        if pending:
                            future, _ = pending
                            future.set_result(SequenceResult(**{key: event[key] for key in RESULT_FIELDS if key in event}))
                    elif kind == 'cursor_check':
                        # 커서 확인은 노트북 응답을 최대 약 0.85초 기다리므로(screen.confirm_cursor),
                        # 이 읽기 스레드를 막지 않게 별도 스레드에서 처리한다.
                        threading.Thread(target=self._confirm_cursor, args=(process, event), daemon=True).start()
                    elif kind == 'error':
                        # ready 전의 error 는 시작 실패이고, 그 뒤의 error 는 요청 하나의 실패라 로그만 남긴다.
                        if not ready.done():
                            ready.set_exception(RuntimeError(event['error']))
                        else:
                            self.log(f'C++ HID 오류 · {event["error"]}')
        except (OSError, ValueError, TypeError, KeyError) as error:
            self.log(f'C++ HID 응답 오류 · {error}')
        finally:
            with self._lock:
                pending = {}
                if self._process is process:
                    self._status = {}
                    pending, self._pending = self._pending, {}
            if not ready.done():
                ready.set_exception(ConnectionError('C++ HID가 연결 준비 전에 종료됐습니다.'))
            for future, total in pending.values():
                future.set_result(SequenceResult('failed', total, error='C++ HID 프로세스와 연결이 끊겼습니다.'))

    def _confirm_cursor(self, process, event):
        """_confirm_cursor 는 C++ 의 커서 확인 요청에 cursor_check 결과로 답합니다(임시 스레드).

        goto 직후 클릭·키 입력 전에 노트북의 실제 커서가 목표에 있는지 확인해, 엉뚱한 곳 클릭을 막으려는 것이다.
        확인 함수가 없으면 미확인(False)으로 답해 C++ 가 'cursor_unconfirmed' 로 시퀀스를 멈추게 한다.
        답하는 사이 프로세스가 바뀌었거나 닫혔으면 보내지 않는다(C++ 는 시간 초과로 처리한다).
        """
        confirmed, detail = self.cursor_check(event['x'], event['y']) if self.cursor_check else (False, '커서 확인 서비스 없음')
        with self._lock:
            if self._process is process and not process.stdin.closed:
                try:
                    self._send({'type': 'cursor_result', 'id': event['id'], 'step': event['step'],
                                'confirmed': confirmed, 'detail': detail})
                except OSError:
                    pass

    def _send(self, message):
        """_send 는 메시지 하나를 한 줄 JSON 으로 C++ stdin 에 씁니다.

        여러 스레드가 동시에 쓰면 줄이 섞이므로 호출자가 _lock 을 잡은 상태에서 불러야 한다.
        프로세스가 없거나 끝났으면 ConnectionError(OSError 의 하위 클래스라 호출자의 except OSError 에 걸린다).
        """
        process = self._process
        if process is None or process.poll() is not None:
            raise ConnectionError('C++ HID 프로세스가 실행 중이어야 합니다.')
        process.stdin.write(json.dumps(message, separators=(',', ':')) + '\n')
        process.stdin.flush()

    def status(self):
        """status 는 C++ 에 새 상태를 요청하고, 지금까지 받은 마지막 상태 사본을 돌려줍니다.

        응답은 비동기로 _receive 가 갱신하므로 반환값은 이번 요청 직전의 스냅숏이다(주기 호출을 전제로 한다).
        프로세스가 없거나 끝났으면 빈 사전({}, 곧 running 아님)을 돌려준다.
        """
        with self._lock:
            if self._process is not None and self._process.poll() is None:
                try:
                    self._send({'type': 'status'})
                except OSError:
                    return {}
                return self._status.copy()
            return {}

    def submit_sequence(self, sequence, *, jitter=True):
        """submit_sequence 는 시퀀스를 검증·변환해 C++ 에 제출하고 Future[SequenceResult] 를 돌려줍니다.

        C++ 로 보내기 전에 파이썬 검증기로 같은 규칙을 검사해, 잘못된 시퀀스는 호출 스레드에서 ValueError 로 바로 알린다.
        화면 크기는 C++ main 의 고정값과 같은 1920×1080 이다. 이미 대기 중인 시퀀스가 있으면 'busy' 결과가 담긴 Future.
        전송 실패면 'failed' 가 담긴 Future. seed 는 현재 ns 이고 jitter=False 면 C++ 가 무작위 가산을 쓰지 않는다.
        """
        steps = validate_sequence(sequence, 1920, 1080)
        compiled = []
        for step in steps:
            argument = step.argument
            if step.name == 'keyboard_string':
                # C++ 형식: [[글자마다 [(수정키, [usage]), ...]], 간격 ms]. layout 은 이미 반영돼 버린다.
                characters, interval, _ = argument
                argument = [[[(mods, [usage]) for mods, usage in strokes] for strokes in characters], interval]
            compiled.append((step.name, argument))
        future = Future()
        with self._lock:
            if self._pending:
                future.set_result(SequenceResult('busy', len(steps), error='another sequence is running'))
                return future
            ident = next(self._ids)
            self._pending[ident] = future, len(steps)
            try:
                self._send({'type': 'submit', 'id': ident, 'jitter': jitter, 'seed': time.time_ns(),
                            'steps': compiled, 'verify_cursor': self.cursor_check is not None})
            except OSError as error:
                self._pending.pop(ident)
                future.set_result(SequenceResult('failed', len(steps), error=str(error)))
        return future

    def cancel_sequence(self):
        """cancel_sequence 는 C++ 에 실행 중인 시퀀스 취소를 요청합니다.

        결과는 C++ 가 눌린 입력을 뗀 뒤 'cancelled' result 로 따로 온다. 프로세스가 없으면 조용히 무시한다.
        """
        with self._lock:
            try:
                self._send({'type': 'cancel'})
            except OSError:
                pass

    def stop(self, timeout=8):
        """stop 은 C++ 에 종료를 요청하고 끝나기를 기다린 뒤, 남은 Future 를 'failed' 로 끝냅니다.

        C++ 가 종료하면서 입력을 떼고 BLE 를 해제하게 하려고 먼저 shutdown 을 보내고 stdin 을 닫는다.
        timeout 초(기본 8) 안에 끝나지 않으면 terminate 후 3초 더 기다린다.
        """
        with self._lock:
            process = self._process
            if process is None:
                return
            try:
                self._send({'type': 'shutdown'})
            except OSError:
                pass
            finally:
                # stdin EOF 도 C++ 의 getline 루프를 끝내므로, shutdown 을 못 보내도 종료된다.
                process.stdin.close()
        try:
            process.wait(timeout)
        except subprocess.TimeoutExpired:
            process.terminate()
            process.wait(3)
        finally:
            with self._lock:
                self._process = None
                self._status = {}
                pending, self._pending = self._pending, {}
            for future, total in pending.values():
                future.set_result(SequenceResult('failed', total, error='C++ HID가 종료됐습니다.'))
