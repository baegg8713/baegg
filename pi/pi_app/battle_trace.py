"""Write battle diagnostics off the Tk and video threads."""
import hashlib
import json
import queue
import threading
import time
from datetime import datetime


class BattleTrace:
    def __init__(self, directory, events, *, manifest='trace.jsonl'):
        self.directory = directory
        self.events = events
        self.manifest = manifest
        self.pending = queue.Queue(maxsize=128 if manifest == 'frames.jsonl' else 64)
        self.stop = threading.Event()
        self.dropped = 0
        self.worker = threading.Thread(target=self.run, daemon=True)
        self.worker.start()

    def new_battle(self, number):
        session = self.new_session()
        return session.with_name(f'{session.name}_battle_{number}')

    def new_session(self):
        return self.directory / datetime.now().strftime('%Y%m%d_%H%M%S_%f')

    def record(self, directory, event, *, image=None, image_name=None, **details):
        if self.stop.is_set():
            return
        entry = {'event': event, 'time': datetime.now().isoformat(timespec='milliseconds'),
                 'monotonic': time.monotonic(), **details}
        try:
            self.pending.put_nowait((directory, entry, image, image_name))
        except queue.Full:
            self.dropped += 1
            if self.dropped == 1 and image_name:
                self.events.put(('log', '영상 저장 대기열 초과 · 일부 수신 JPG 생략'))

    def run(self):
        path = None
        images = 0
        while not self.stop.is_set() or not self.pending.empty():
            try:
                directory, entry, image, image_name = self.pending.get(timeout=.2)
            except queue.Empty:
                continue
            try:
                directory.mkdir(parents=True, exist_ok=True)
                if directory != path:
                    path, images = directory, 0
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
        self.stop.set()
        self.worker.join(timeout=timeout)
