"""노트북 화면 프레임을 어떤 조건으로 요청할지 정하고, 받은 JPEG 를 별도 스레드에서 해석해 최신 결과로 보관합니다.

계층: 해석·판단(수신 정책 + 프레임 해석 큐). 소켓 수신기(screen.ScreenFeed)는 JPEG 를 넘기기만 하고 해석하지 않는다.
스레드 셋이 만난다:
- Tk 메인 스레드(decision.py): configure·snapshot·request_reason 으로 요청 조건을 정하고 결과를 가져간다.
- 소켓 스레드(ScreenFeed): request 로 지금 조건을 읽고 offer 로 프레임을 넘긴다.
- 해석 스레드(_interpret, 이 모듈 소유): frame_analysis.classify_battle_frame 으로 판독한다.
공유 상태는 모두 self._wake(Condition) 의 락으로 보호한다.
"""
from collections import deque
from dataclasses import dataclass
import threading
import time

from .frame_analysis import classify_battle_frame


@dataclass(frozen=True)
class FrameRequest:
    """FrameRequest 는 소켓 스레드가 노트북에 프레임을 요청할 조건 한 벌입니다.

    프레임마다 어떤 조건에서 요청된 것인지 붙여 다니게 해, 조건이 바뀐 뒤 늦게 도착한 프레임을 객체 동일성(is)으로 버립니다.
    key 는 decision 이 만든 상태 키(캐릭터 상태·세션·전투 번호…), rate 는 FPS(0=쉼, 1=한 장),
    mode 는 판독 종류('pattern'·'camera'·'retreat' 또는 None=판독 안 함), recording 은 전투 불가 영상 기록 ID(ns),
    record_until 은 기록 종료 monotonic 초, reason 은 전투 거절 14 사진 한 장 요청 여부다.
    """
    key: tuple | None = None
    rate: int = 0
    mode: str | None = None
    recording: int | None = None
    record_until: float = 0
    reason: bool = False


@dataclass(frozen=True)
class ReceivedFrame:
    """ReceivedFrame 은 소켓 스레드가 받은 프레임 하나와 그 수신 맥락입니다.

    해석 스레드가 이 프레임이 아직 유효한지(같은 요청·같은 연결) 판단하려면 수신 당시 조건이 함께 와야 합니다.
    connection 은 연결 세대 번호, jpeg 는 없을 수 있다(창 없음·캡처 실패), game_visible 은 거상 창 프레임(GSC1)인지,
    requested_at 은 요청한 monotonic 초, timing 은 진단용 시각·크기 dict(해석 후 ready_at 등이 채워진다).
    """
    requested: FrameRequest
    connection: int
    jpeg: bytes | None
    game_visible: bool
    detail: str
    requested_at: float
    timing: dict


class FrameInterpretation:
    """FrameInterpretation 은 프레임 요청 조건·최신 해석 결과·연결 상태를 들고, 해석 스레드를 소유하는 객체입니다.

    해석(OpenCV)이 수신보다 느릴 때 쌓인 프레임을 다 처리하면 판단이 점점 늦어지므로, 대기 중인 프레임은 가장 새 것 하나만 남깁니다.
    """

    def __init__(self, archive=None, save_reason=None):
        """__init__ 은 상태를 초기화하고 해석 스레드를 바로 시작합니다.

        archive(recording, jpeg, timing) 는 전투 불가 영상 저장 콜백(소켓 스레드에서 불림),
        save_reason(jpeg) 은 거절 14 사진 저장 콜백(해석 스레드에서 불림, 끝날 때까지 해석이 멈춘다)이다.
        """
        self._archive = archive
        self._save_reason = save_reason
        self._wake = threading.Condition()
        self._request = FrameRequest()
        # 거절 14 사진 한 장 요청. 있으면 일반 요청보다 먼저 소켓 스레드에 보인다(request 참고).
        self._reason_request = None
        self._reason_frame = None
        # 연결·끊김마다 1 씩 올라가는 세대 번호. 이전 연결에서 온 프레임을 걸러낸다.
        self._connection = 0
        # 해석을 기다리는 최신 프레임 하나(새 프레임이 오면 덮어쓴다).
        self._pending = None
        # 마지막 해석 결과 8튜플: (key, jpeg, pattern, detail, camera, requested_at, timing, scene).
        # decision.py 가 인덱스로 읽으므로 순서를 바꾸면 안 된다.
        self._latest = None
        # 전투 판독 결과를 Tk 주기 사이에 놓치지 않도록 최근 8개를 모아 둔다(10 FPS 에서 약 0.8초분).
        self._battle_frames = deque(maxlen=8)
        self._status = '노트북 연결 대기'
        self._closed = False
        self._worker = threading.Thread(target=self._interpret, name='image interpretation', daemon=True)
        self._worker.start()

    def configure(self, key, rate, mode, recording=None, record_until=0):
        """configure 는 Tk 스레드가 매 주기 부르는 요청 조건 갱신이며, 값이 바뀐 경우에만 새 FrameRequest 로 바꿉니다.

        같은 값이면 기존 객체를 유지해야 is 비교로 진행 중인 프레임이 버려지지 않습니다.
        조건이 바뀌면 이전 조건의 해석 결과(_latest·_battle_frames)는 버린다.
        """
        request = FrameRequest(key, rate, mode, recording, record_until)
        with self._wake:
            if request != self._request:
                self._request = request
                self._latest = None
                self._battle_frames.clear()
                # 연결 대기·수신 시작 실패 같은 연결 문제 문구는 조건 변경으로 덮지 않는다.
                if self._status not in ('노트북 연결 대기',) and not self._status.startswith('영상 수신 시작 실패'):
                    self._status = '노트북 연결됨'

    def request(self):
        """request 는 소켓 스레드가 지금 보낼 요청 조건을 돌려줍니다.

        거절 사진 요청이 걸려 있으면 그것이 우선이라, 일반 요청보다 먼저 사진 한 장이 오게 합니다.
        """
        with self._wake:
            return self._reason_request or self._request

    def request_reason(self):
        """request_reason 은 전투 거절 14 화면 한 장(rate=1, reason=True)을 요청합니다.

        decision.py 가 패킷 처리 중에 부르며, 화면 저장을 패킷 처리와 분리하려고 요청만 걸어 둡니다.
        """
        with self._wake:
            self._reason_request = FrameRequest(rate=1, reason=True)

    def connected(self):
        """connected 는 새 연결이 생겼음을 기록하고 그 연결의 세대 번호를 돌려줍니다(소켓 스레드).

        세대 번호를 올려 이전 연결에서 해석 중이던 프레임이 새 연결 결과로 섞이지 않게 합니다.
        """
        with self._wake:
            self._connection += 1
            self._status = '노트북 연결됨'
            return self._connection

    def disconnected(self, reason='노트북 연결 대기'):
        """disconnected 는 연결이 끊겼음을 기록하고 이전 연결의 해석 결과를 버립니다(소켓 스레드).

        끊긴 뒤에 오래된 화면으로 전투 판단을 계속하지 않게 하기 위해서이고, reason 은 화면에 보일 상태 문구입니다.
        """
        with self._wake:
            self._connection += 1
            self._latest = None
            self._battle_frames.clear()
            self._status = reason

    def offer(self, frame):
        """offer 는 소켓 스레드가 받은 모든 프레임을 넘기는 입구이며, 해석 대기 자리에는 가장 새 프레임만 둡니다.

        해석이 밀려도 오래된 프레임을 차례로 처리하지 않고 늘 최신 화면으로 판단하게 하기 위해서입니다.
        영상 기록 중이면 해석과 무관하게 모든 JPEG 를 archive 로 넘긴다.
        """
        with self._wake:
            if self._closed:
                return
            if frame.requested.reason:
                # 지금 걸려 있는 거절 사진 요청과 같은 연결의 응답일 때만 받는다. 그 외 reason 프레임은 버린다.
                if (frame.requested is self._reason_request and frame.connection == self._connection
                        and frame.jpeg):
                    self._reason_request = None
                    self._reason_frame = frame.jpeg
                    self._wake.notify()
                return
            self._pending = frame
            self._wake.notify()
        # archive 는 디스크 큐에 넣는 일이라 락 밖에서 불러 Tk 스레드의 configure·snapshot 을 막지 않는다.
        # record_until 이전에 요청한 프레임만 저장해, 기록 구간이 끝난 뒤 도착한 프레임은 넣지 않는다.
        if (self._archive and frame.requested.recording is not None and frame.jpeg
                and frame.requested_at < frame.requested.record_until):
            self._archive(frame.requested.recording, frame.jpeg, frame.timing.copy())

    def snapshot(self, *, drain=False):
        """snapshot 은 Tk 스레드가 현재 상태 문구와 최신 해석 결과를 가져가는 출구입니다.

        drain=True 면 모아 둔 전투 프레임 목록도 비우며 함께 돌려줘, 판단 주기 사이의 프레임을 하나도 건너뛰지 않게 합니다.
        반환: (status, latest) 또는 drain 이면 (status, latest, frames).
        """
        with self._wake:
            if not drain:
                return self._status, self._latest
            frames = list(self._battle_frames)
            self._battle_frames.clear()
            return self._status, self._latest, frames

    def close(self):
        """close 는 해석 스레드를 멈추고 최대 0.5초 기다립니다.

        앱 종료를 오래 막지 않으려고 기다림에 상한을 둡니다(스레드는 daemon 이라 남아도 종료를 막지 않는다).
        """
        with self._wake:
            self._closed = True
            self._wake.notify_all()
        self._worker.join(timeout=.5)

    def _interpret(self):
        """_interpret 는 해석 스레드 본체로, 대기 프레임을 꺼내 판독하고 최신 결과를 갱신합니다.

        OpenCV 판독은 락 밖에서 해 소켓·Tk 스레드가 기다리지 않게 하고, 결과를 쓸 때 요청·연결이 그대로인지 다시 확인합니다.
        'pattern' 모드의 배치 판정은 같은 요청·연결에서 연속 두 프레임이 같아야 확정한다(오판 한 장으로 전투 배치를 정하지 않게).
        """
        # 직전 배치 판독 (요청 객체, 연결 번호, 서명). 연속 두 프레임 확인에 쓴다.
        previous_pattern = None
        while True:
            with self._wake:
                self._wake.wait_for(lambda: self._closed or self._pending is not None or self._reason_frame is not None)
                reason, self._reason_frame = self._reason_frame, None
                if reason is None:
                    frame, self._pending = self._pending, None
                    # 깨어났는데 처리할 것이 없으면 close 된 것이다. 남은 프레임은 다 처리하고 끝난다.
                    if frame is None:
                        return
                    current = frame.requested is self._request and frame.connection == self._connection
            if reason is not None:
                # 사진 저장(외부 후처리 프로세스 포함)은 이 스레드에서 끝날 때까지 기다린다. 그동안 판독은 멈춘다.
                if self._save_reason:
                    self._save_reason(reason)
                continue
            # 기다리는 사이 요청이나 연결이 바뀌었으면 해석할 가치가 없다.
            if not current:
                continue
            pattern = camera = scene = None
            detail = frame.detail
            # 판독 모드가 있고, JPEG 가 있으며, 거상 창 프레임(GSC1)일 때만 판독한다. 바탕화면 프레임은 보여 주기만 한다.
            if frame.requested.mode and frame.jpeg and frame.game_visible:
                try:
                    pattern, detail, direction, camera, scene = classify_battle_frame(frame.jpeg, frame.requested.mode)
                    if frame.requested.mode == 'pattern' and (pattern or detail.startswith('예외 패턴')):
                        # 정상 배치는 (내 방향, 상대 방향들), 예외 배치는 (내 방향, 사유 문구) 로 비교한다.
                        signature = (pattern[1], pattern[2]) if pattern else (direction, detail)
                        candidate = (frame.requested, frame.connection, signature)
                        confirmed = (previous_pattern is not None and previous_pattern[0] is frame.requested
                                     and previous_pattern[1:] == candidate[1:])
                        previous_pattern = candidate
                        if not confirmed:
                            pattern = None
                            detail += ' · 다음 프레임 확인'
                        elif pattern is None:
                            # 예외 배치가 두 번 확인되면 상대 방향이 빈 pattern 으로 바꿔 넘긴다.
                            # decision.py 는 상대가 2부대가 아니면 '3부대 조건 불충족' 으로 퇴각한다.
                            pattern = (detail, direction, (), None)
                    else:
                        previous_pattern = None
                except Exception as error:
                    # 한 프레임의 판독 오류로 해석 스레드가 죽으면 이후 모든 판단이 멈추므로, 문구로 남기고 계속한다.
                    previous_pattern = None
                    detail = f'미니맵 분석 실패 · {error}'
            else:
                previous_pattern = None
            frame.timing.update(ready_at=time.monotonic(), analyzed_wall_ns=time.time_ns())
            with self._wake:
                # 판독하는 동안 요청·연결이 바뀌었으면 결과를 버린다.
                if frame.requested is self._request and frame.connection == self._connection:
                    self._latest = (frame.requested.key, frame.jpeg, pattern, detail, camera,
                                    frame.requested_at, frame.timing, scene)
                    if frame.requested.mode:
                        self._battle_frames.append(self._latest)
                    self._status = detail
