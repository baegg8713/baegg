"""IPC client for native HID and desktop cursor confirmations."""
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


RESULT_FIELDS = {field.name for field in fields(SequenceResult)}


def reserve_input_cpu():
    """Keep Pi app workers off the selected CPU before starting any app threads."""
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
    def __init__(self, path=None, *, log=print, simulate=False, cursor_check=None):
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
            process = self._process = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                                       stderr=subprocess.PIPE, text=True, encoding='utf-8', bufsize=1)
            ready = self._ready = Future()
        threading.Thread(target=self._receive, args=(process, ready), name='HID IPC replies', daemon=True).start()
        threading.Thread(target=self._read_diagnostics, args=(process,), name='HID diagnostics', daemon=True).start()
        try:
            ready.result(timeout)
        except Exception:
            self.stop()
            raise

    def _read_diagnostics(self, process):
        with process.stderr as stream:
            for line in stream:
                self.log(line.rstrip())

    def _receive(self, process, ready):
        try:
            with process.stdout as stream:
                for line in stream:
                    event = json.loads(line)
                    kind = event['type']
                    if kind in ('ready', 'status'):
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
                        threading.Thread(target=self._confirm_cursor, args=(process, event), daemon=True).start()
                    elif kind == 'error':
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
        confirmed, detail = self.cursor_check(event['x'], event['y']) if self.cursor_check else (False, '커서 확인 서비스 없음')
        with self._lock:
            if self._process is process and not process.stdin.closed:
                try:
                    self._send({'type': 'cursor_result', 'id': event['id'], 'step': event['step'],
                                'confirmed': confirmed, 'detail': detail})
                except OSError:
                    pass

    def _send(self, message):
        process = self._process
        if process is None or process.poll() is not None:
            raise ConnectionError('C++ HID 프로세스가 실행 중이어야 합니다.')
        process.stdin.write(json.dumps(message, separators=(',', ':')) + '\n')
        process.stdin.flush()

    def status(self):
        with self._lock:
            if self._process is not None and self._process.poll() is None:
                try:
                    self._send({'type': 'status'})
                except OSError:
                    return {}
                return self._status.copy()
            return {}

    def submit_sequence(self, sequence, *, jitter=True):
        steps = validate_sequence(sequence, 1920, 1080)
        compiled = []
        for step in steps:
            argument = step.argument
            if step.name == 'keyboard_string':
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
        with self._lock:
            try:
                self._send({'type': 'cancel'})
            except OSError:
                pass

    def stop(self, timeout=8):
        with self._lock:
            process = self._process
            if process is None:
                return
            try:
                self._send({'type': 'shutdown'})
            except OSError:
                pass
            finally:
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
