"""Frame intake policy and interpretation. The socket reader only hands off JPEGs."""
from collections import deque
from dataclasses import dataclass
import threading
import time

from .frame_analysis import classify_battle_frame


@dataclass(frozen=True)
class FrameRequest:
    key: tuple | None = None
    rate: int = 0
    mode: str | None = None
    recording: int | None = None
    record_until: float = 0
    reason: bool = False


@dataclass(frozen=True)
class ReceivedFrame:
    requested: FrameRequest
    connection: int
    jpeg: bytes | None
    game_visible: bool
    detail: str
    requested_at: float
    timing: dict


class FrameInterpretation:
    def __init__(self, archive=None, save_reason=None):
        self._archive = archive
        self._save_reason = save_reason
        self._wake = threading.Condition()
        self._request = FrameRequest()
        self._reason_request = None
        self._reason_frame = None
        self._connection = 0
        self._pending = None
        self._latest = None
        self._battle_frames = deque(maxlen=8)
        self._status = '노트북 연결 대기'
        self._closed = False
        self._worker = threading.Thread(target=self._interpret, name='image interpretation', daemon=True)
        self._worker.start()

    def configure(self, key, rate, mode, recording=None, record_until=0):
        request = FrameRequest(key, rate, mode, recording, record_until)
        with self._wake:
            if request != self._request:
                self._request = request
                self._latest = None
                self._battle_frames.clear()
                if self._status not in ('노트북 연결 대기',) and not self._status.startswith('영상 수신 시작 실패'):
                    self._status = '노트북 연결됨'

    def request(self):
        with self._wake:
            return self._reason_request or self._request

    def request_reason(self):
        with self._wake:
            self._reason_request = FrameRequest(rate=1, reason=True)

    def connected(self):
        with self._wake:
            self._connection += 1
            self._status = '노트북 연결됨'
            return self._connection

    def disconnected(self, reason='노트북 연결 대기'):
        with self._wake:
            self._connection += 1
            self._latest = None
            self._battle_frames.clear()
            self._status = reason

    def offer(self, frame):
        """Take ownership of every frame. Keep the newest waiting frame for analysis."""
        with self._wake:
            if self._closed:
                return
            if frame.requested.reason:
                if (frame.requested is self._reason_request and frame.connection == self._connection
                        and frame.jpeg):
                    self._reason_request = None
                    self._reason_frame = frame.jpeg
                    self._wake.notify()
                return
            self._pending = frame
            self._wake.notify()
        if (self._archive and frame.requested.recording is not None and frame.jpeg
                and frame.requested_at < frame.requested.record_until):
            self._archive(frame.requested.recording, frame.jpeg, frame.timing.copy())

    def snapshot(self, *, drain=False):
        with self._wake:
            if not drain:
                return self._status, self._latest
            frames = list(self._battle_frames)
            self._battle_frames.clear()
            return self._status, self._latest, frames

    def close(self):
        with self._wake:
            self._closed = True
            self._wake.notify_all()
        self._worker.join(timeout=.5)

    def _interpret(self):
        previous_pattern = None
        while True:
            with self._wake:
                self._wake.wait_for(lambda: self._closed or self._pending is not None or self._reason_frame is not None)
                reason, self._reason_frame = self._reason_frame, None
                if reason is None:
                    frame, self._pending = self._pending, None
                    if frame is None:
                        return
                    current = frame.requested is self._request and frame.connection == self._connection
            if reason is not None:
                if self._save_reason:
                    self._save_reason(reason)
                continue
            if not current:
                continue
            pattern = camera = scene = None
            detail = frame.detail
            if frame.requested.mode and frame.jpeg and frame.game_visible:
                try:
                    pattern, detail, direction, camera, scene = classify_battle_frame(frame.jpeg, frame.requested.mode)
                    if frame.requested.mode == 'pattern' and (pattern or detail.startswith('예외 패턴')):
                        signature = (pattern[1], pattern[2]) if pattern else (direction, detail)
                        candidate = (frame.requested, frame.connection, signature)
                        confirmed = (previous_pattern is not None and previous_pattern[0] is frame.requested
                                     and previous_pattern[1:] == candidate[1:])
                        previous_pattern = candidate
                        if not confirmed:
                            pattern = None
                            detail += ' · 다음 프레임 확인'
                        elif pattern is None:
                            pattern = (detail, direction, (), None)
                    else:
                        previous_pattern = None
                except Exception as error:
                    previous_pattern = None
                    detail = f'미니맵 분석 실패 · {error}'
            else:
                previous_pattern = None
            frame.timing.update(ready_at=time.monotonic(), analyzed_wall_ns=time.time_ns())
            with self._wake:
                if frame.requested is self._request and frame.connection == self._connection:
                    self._latest = (frame.requested.key, frame.jpeg, pattern, detail, camera,
                                    frame.requested_at, frame.timing, scene)
                    if frame.requested.mode:
                        self._battle_frames.append(self._latest)
                    self._status = detail
