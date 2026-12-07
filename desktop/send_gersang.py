#!/usr/bin/env python3
"""Windows DXcam → Pi TCP/JPEG, 20 FPS by default."""
import argparse
import hashlib
import inspect
import json
import queue
import socket
import select
import struct
import time
import sys
import ctypes
from pathlib import Path
from threading import Event, Thread
from ctypes import wintypes
import cv2

HEADER = struct.Struct('!4sQQI')  # magic, sequence, sender wall time ns, JPEG length
MAGIC = b'GSC1'
BATTLE_REQUEST_FLAG = 1 << 63
DESKTOP_CONTROL_FLAG = 1 << 62
CURSOR_POSITION = struct.Struct('!Bii')
RECORDING_ID = struct.Struct('!Q')


class SentFrames:
    def __init__(self):
        self.directory = Path(__file__).resolve().parent / 'logs' / 'video_tx'
        self.pending = queue.Queue(maxsize=128)
        self.stop = Event()
        self.dropped = 0
        self.worker = Thread(target=self.run, daemon=True)
        self.worker.start()

    def record(self, recording, jpeg, **timing):
        if self.stop.is_set():
            return
        try:
            self.pending.put_nowait((recording, jpeg, timing))
        except queue.Full:
            self.dropped += 1
            if self.dropped == 1:
                print('[TRACE] JPEG writer is behind; some frames will be missing', flush=True)

    def run(self):
        while not self.stop.is_set() or not self.pending.empty():
            try:
                recording, jpeg, timing = self.pending.get(timeout=.2)
            except queue.Empty:
                continue
            try:
                directory = self.directory / f'rejection_{recording}'
                directory.mkdir(parents=True, exist_ok=True)
                name = f'{timing["sequence"]:08d}_{timing["sender_ns"]}.jpg'
                (directory / name).write_bytes(jpeg)
                timing.update(image=name, sha256=hashlib.sha256(jpeg).hexdigest(), dropped=self.dropped)
                with (directory / 'frames.jsonl').open('a', encoding='utf-8') as manifest:
                    manifest.write(json.dumps(timing) + '\n')
            except OSError as error:
                self.stop.set()
                print(f'[TRACE] JPEG log stopped: {error}', flush=True)
                return

    def close(self):
        self.stop.set()
        self.worker.join(timeout=3)


def window_rect(title):
    u = ctypes.WinDLL('user32', use_last_error=True)
    u.FindWindowW.argtypes = (wintypes.LPCWSTR, wintypes.LPCWSTR)
    u.FindWindowW.restype = wintypes.HWND
    u.IsIconic.argtypes = (wintypes.HWND,)
    u.IsIconic.restype = wintypes.BOOL
    u.GetClientRect.argtypes = (wintypes.HWND, ctypes.POINTER(wintypes.RECT))
    u.GetClientRect.restype = wintypes.BOOL
    u.ClientToScreen.argtypes = (wintypes.HWND, ctypes.POINTER(wintypes.POINT))
    u.ClientToScreen.restype = wintypes.BOOL
    w = u.FindWindowW(None, title)
    if not w:
        raise LookupError(f'Window {title!r} not found')
    if u.IsIconic(w):
        raise RuntimeError(f'Window {title!r} minimized')
    r, p = wintypes.RECT(), wintypes.POINT(0, 0)
    if not u.GetClientRect(w, ctypes.byref(r)) or not u.ClientToScreen(w, ctypes.byref(p)):
        raise RuntimeError('Cannot read window coordinates')
    return p.x, p.y, p.x+r.right-r.left, p.y+r.bottom-r.top


def read_exact(sock, size):
    data = bytearray()
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        if not chunk:
            raise ConnectionError('Pi disconnected')
        data.extend(chunk)
    return data


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--pi-ip', default='10.42.1.1')
    p.add_argument('--port', type=int, default=9001)
    p.add_argument('--fps', type=int, default=20)
    p.add_argument('--width', type=int, default=1280, help='0 = original width')
    p.add_argument('--quality', type=int, default=80)
    p.add_argument('--window', default='Gersang')
    scope = p.add_mutually_exclusive_group()
    scope.add_argument('--desktop', dest='desktop', action='store_true', help='Send the entire primary display (default)')
    scope.add_argument('--window-only', dest='desktop', action='store_false', help='Crop to the game client')
    p.set_defaults(desktop=True)
    p.add_argument('--test', action='store_true', help='Synthetic moving pattern (no DXcam needed)')
    a = p.parse_args()
    if not 1 <= a.fps <= 60 or not 1 <= a.quality <= 100 or a.width < 0:
        p.error('fps 1..60, quality 1..100, width >= 0')
    camera = None
    get_cursor = None
    timestamped = False
    if not a.test:
        if sys.platform != 'win32': p.error('Windows required, or use --test')
        try: ctypes.windll.user32.SetProcessDPIAware()
        except Exception: pass
        get_cursor = ctypes.windll.user32.GetPhysicalCursorPos
        get_cursor.argtypes = (ctypes.POINTER(wintypes.POINT),)
        get_cursor.restype = wintypes.BOOL
        import dxcam
        camera = dxcam.create(output_idx=0, output_color='BGR')
        try:
            timestamped = 'with_timestamp' in inspect.signature(camera.get_latest_frame).parameters
        except (TypeError, ValueError):
            pass
        camera.start(target_fps=a.fps, video_mode=True)
    else:
        import numpy as np
    seq = 0
    trace = SentFrames()
    print(f'[INFO] target={a.pi_ip}:{a.port} fps={a.fps} width={a.width} quality={a.quality}', flush=True)
    print(f'[TRACE] Rejection recordings: {trace.directory}', flush=True)
    try:
        while True:
            try:
                with socket.create_connection((a.pi_ip,a.port), timeout=2) as sock:
                    sock.settimeout(0.5)
                    sock.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1)
                    sock.setsockopt(socket.SOL_SOCKET,socket.SO_SNDBUF,128*1024)
                    print('[CONNECTED]', flush=True)
                    # The integrated Pi app sends a greeting. The standalone viewer
                    # expects the original continuous JPEG stream.
                    controlled = bool(select.select([sock], [], [], 0.5)[0])
                    if controlled and sock.recv(1) != b'P':
                        raise ConnectionError('Invalid Pi greeting')
                    due = last_log = time.monotonic()
                    n = byte_count = 0
                    while True:
                        recording = None
                        request_received_ns = None
                        source_timestamp_s = None
                        acquired_counter_s = None
                        if controlled:
                            sock.settimeout(None)
                            request_byte = sock.recv(1)
                            request_received_ns = time.time_ns()
                            sock.settimeout(2)
                            if request_byte == b'X':
                                point = wintypes.POINT()
                                valid = bool(get_cursor and get_cursor(ctypes.byref(point)))
                                sock.sendall(CURSOR_POSITION.pack(valid, point.x, point.y))
                                continue
                            if request_byte == b'R':
                                recording, = RECORDING_ID.unpack(read_exact(sock, RECORDING_ID.size))
                            elif request_byte not in (b'F', b'B'):
                                raise ConnectionError('Pi disconnected')
                        else:
                            delay = due-time.monotonic()
                            if delay > 0: time.sleep(delay)
                            due = max(due+1/a.fps,time.monotonic())
                        frame_magic = MAGIC
                        flags = (BATTLE_REQUEST_FLAG | DESKTOP_CONTROL_FLAG) if controlled else 0
                        try:
                            if a.test:
                                frame = np.zeros((360,640,3),dtype=np.uint8)
                                x = seq*7 % 540
                                cv2.rectangle(frame,(x,120),(x+90,210),(0,200,255),-1)
                                cv2.putText(frame,f'FRAME {seq}',(15,60),0,1,(255,255,255),2)
                                captured = time.time_ns()
                            else:
                                sample = camera.get_latest_frame(with_timestamp=True) if timestamped else camera.get_latest_frame()
                                captured = time.time_ns()
                                acquired_counter_s = time.perf_counter()
                                if sample is None: raise RuntimeError('No captured frame')
                                if timestamped:
                                    frame, source_timestamp_s = sample
                                else:
                                    frame = sample
                                if not a.desktop:
                                    x,y,r,b = window_rect(a.window)
                                    h,w = frame.shape[:2]
                                    if not (0 <= x < r <= w and 0 <= y < b <= h):
                                        raise RuntimeError(f'Game client outside primary monitor: {(x,y,r,b)}, monitor={w}x{h}')
                                    frame = frame[y:b,x:r]
                                elif controlled and not ctypes.windll.user32.FindWindowW(None, a.window):
                                    frame_magic = b'DNON'
                            h,w = frame.shape[:2]
                            if a.width and a.width != w:
                                frame = cv2.resize(frame,(a.width,max(1,round(h*a.width/w))),interpolation=cv2.INTER_AREA if a.width<w else cv2.INTER_LINEAR)
                            ok, jpg = cv2.imencode('.jpg',frame,[cv2.IMWRITE_JPEG_QUALITY,a.quality])
                            if not ok: raise RuntimeError('JPEG encoding failed')
                        except (RuntimeError, LookupError, ValueError, cv2.error) as e:
                            if controlled:
                                code = b'NONE' if isinstance(e, LookupError) else b'FAIL'
                                sock.sendall(HEADER.pack(code,seq | flags,time.time_ns(),0))
                            print('[CAPTURE]',e,flush=True)
                            time.sleep(.5)
                            continue
                        seq += 1
                        packet = jpg.tobytes()
                        wire_seq = seq | flags
                        send_started_ns = time.time_ns()
                        sock.sendall(HEADER.pack(frame_magic,wire_seq,captured,len(packet))+packet)
                        sent_ns = time.time_ns()
                        if recording is not None:
                            source_age_ms = ((acquired_counter_s - source_timestamp_s) * 1000
                                             if source_timestamp_s else None)
                            trace.record(recording, packet, sequence=seq, sender_ns=captured, bytes=len(packet),
                                         request_received_ns=request_received_ns, dxcam_frame_timestamp_s=source_timestamp_s,
                                         dxcam_age_ms=source_age_ms,
                                         send_started_ns=send_started_ns, sent_ns=sent_ns)
                        n += 1; byte_count += len(packet)
                        now=time.monotonic()
                        if now-last_log >= 2:
                            elapsed=now-last_log
                            print(f'[TX] {n/elapsed:.1f} FPS | {byte_count*8/elapsed/1e6:.1f} Mbps | seq={seq}',flush=True)
                            n=byte_count=0; last_log=now
            except OSError as e:
                print(f'[RECONNECT] {e}',flush=True)
                time.sleep(1)
    except KeyboardInterrupt:
        print('\n[STOP]')
    finally:
        trace.close()
        if camera is not None:
            camera.stop(); camera.release()

if __name__=='__main__': main()
