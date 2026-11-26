"""전투 진단 기록(JSONL + JPEG)을 Tk·영상 스레드 밖의 전용 스레드에서 파일로 씁니다.

계층: 도구(진단 기록, 파일 I/O). decision.py 가 두 개를 만든다:
- `logs/battle_diagnostics` (trace.jsonl): 전투마다 프레임·판단·입력 결과를 남긴다.
- `logs/video_rx` (frames.jsonl): 전투 불가 패킷 뒤 수신 JPEG 를 이름 붙여 모두 저장한다(노트북 쪽 기록과 대조용).
호출자는 record 로 큐에 넣기만 하고, 쓰기 실패·적체는 events 큐에 ('log', 문구) 로 알린다.
"""
import hashlib
import json
import queue
import threading
import time
from datetime import datetime


class BattleTrace:
    """BattleTrace 는 진단 항목을 큐에 받아 백그라운드 스레드 하나가 디렉터리별 매니페스트에 덧붙이는 기록기입니다.

    전투 판단(Tk 스레드)과 영상 해석 스레드가 디스크 쓰기로 멈추면 10 FPS 판단이 밀리므로, 쓰기를 분리하고 큐가 차면 버립니다.
    """

    def __init__(self, directory, events, *, manifest='trace.jsonl'):
        """__init__ 은 큐를 만들고 쓰기 스레드를 바로 시작합니다.

        큐 크기는 영상 기록(frames.jsonl, 20 FPS 로 들어온다)이 128, 전투 진단이 64 로, 디스크가 잠시 느려도 견딜 여유입니다.
        스레드는 daemon 이라 close 를 못 불러도 프로세스 종료를 막지 않는다.
        """
        self.directory = directory
        self.events = events
        self.manifest = manifest
        self.pending = queue.Queue(maxsize=128 if manifest == 'frames.jsonl' else 64)
        self.stop = threading.Event()
        # 큐가 가득 차 버린 항목 수. 여러 스레드가 증가시키지만 진단용 수치라 락을 두지 않는다.
        self.dropped = 0
        self.worker = threading.Thread(target=self.run, daemon=True)
        self.worker.start()

    def new_battle(self, number):
        """new_battle 은 전투 번호를 붙인 새 전투 기록 디렉터리 경로를 만듭니다(디렉터리 생성은 쓰기 때).

        시각을 앞에 두어 이름순 정렬이 곧 시간순이 되고, 같은 번호의 전투가 재접속 뒤 반복돼도 겹치지 않게 합니다.
        """
        session = self.new_session()
        return session.with_name(f'{session.name}_battle_{number}')

    def new_session(self):
        """new_session 은 현재 시각(마이크로초까지)으로 이름 지은 하위 디렉터리 경로를 돌려줍니다.

        초 단위만 쓰면 빠르게 연달아 만든 기록이 같은 폴더로 섞일 수 있어 %f 까지 붙입니다.
        """
        return self.directory / datetime.now().strftime('%Y%m%d_%H%M%S_%f')

    def record(self, directory, event, *, image=None, image_name=None, **details):
        """record 는 진단 항목 하나를 큐에 넣고 바로 돌아옵니다(어느 스레드에서 불러도 됩니다).

        호출 스레드를 막지 않으려고 put_nowait 를 쓰고, 가득 차면 버린 뒤 dropped 만 셉니다.
        image 는 JPEG 바이트, image_name 을 주면 그 이름으로 저장하고 해시를 남긴다(영상 대조용).
        time 은 벽시계, monotonic 은 다른 진단의 requested_at 등과 비교하는 단조 시계 값이다.
        """
        if self.stop.is_set():
            return
        entry = {'event': event, 'time': datetime.now().isoformat(timespec='milliseconds'),
                 'monotonic': time.monotonic(), **details}
        try:
            self.pending.put_nowait((directory, entry, image, image_name))
        except queue.Full:
            self.dropped += 1
            # 버릴 때마다 알리면 UI 로그가 넘치므로, 영상 기록에서 처음 버렸을 때 한 번만 알린다.
            if self.dropped == 1 and image_name:
                self.events.put(('log', '영상 저장 대기열 초과 · 일부 수신 JPG 생략'))

    def run(self):
        """run 은 쓰기 스레드 본체로, 큐에서 꺼낸 항목의 이미지와 JSON 한 줄을 디렉터리에 씁니다.

        디스크 오류가 나면 같은 실패를 계속 되풀이하지 않도록 한 번 알리고 기록을 영구히 멈춥니다.
        stop 이 켜져도 큐에 남은 것은 다 쓰고 끝난다(close 의 join 시간 안에서).
        """
        path = None
        images = 0
        while not self.stop.is_set() or not self.pending.empty():
            try:
                # 0.2s 마다 깨어나 stop 을 다시 확인한다.
                directory, entry, image, image_name = self.pending.get(timeout=.2)
            except queue.Empty:
                continue
            try:
                directory.mkdir(parents=True, exist_ok=True)
                # 디렉터리가 바뀌면(새 전투) 이미지 개수 제한을 다시 센다.
                if directory != path:
                    path, images = directory, 0
                # 이름 없는 진단 이미지는 디렉터리당 240장까지만 저장해 디스크를 채우지 않는다.
                # 이름을 준 영상 기록 이미지는 대조에 빠짐이 없어야 하므로 제한하지 않는다.
                if image and (image_name or images < 240):
                    images += 1
                    name = image_name or f'{entry["monotonic"]:.6f}_{entry["event"]}.jpg'
                    (directory / name).write_bytes(image)
                    entry['image'] = name
                    if image_name:
                        entry.update(sha256=hashlib.sha256(image).hexdigest(), dropped=self.dropped)
                elif image:
                    entry['image_limit_reached'] = True
                with (directory / self.manifest).open('a', encoding='utf-8') as log:
                    log.write(json.dumps(entry, ensure_ascii=False) + '\n')
            except OSError as error:
                self.events.put(('log', f'전투 진단 저장 실패 · {error}'))
                self.stop.set()
                break

    def close(self, timeout=.5):
        """close 는 새 기록을 막고 쓰기 스레드가 남은 큐를 비울 때까지 최대 timeout 초 기다립니다.

        앱 종료를 오래 막지 않으려고 기다림에 상한을 두며, 그 안에 못 쓴 항목은 버려진다.
        """
        self.stop.set()
        self.worker.join(timeout=timeout)
