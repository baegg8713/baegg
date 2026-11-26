#!/usr/bin/env python3
"""노트북이 보내는 거상 화면 JPEG 스트림을 TCP 로 받고, 실시간 보기 웹 페이지와 PNG 저장 버튼을 제공하는 독립 실행 수신기.

계층: 외부 수신(TCP 영상 수신) + 간단한 UI(내장 HTTP 페이지). 단독 진단 도구로 쓰인다.
- 노트북 송신기(../desktop/send_gersang.py)가 `HEADER`(24바이트) + JPEG 본문을 연속으로 보내면
  `Receiver.run` 이 백그라운드 스레드에서 받아 가장 최근 한 장만 메모리에 둔다.
- `Handler` 가 브라우저에 `/`(페이지)·`/status`·`/frame.jpg`·`/capture`(PNG 저장)를 제공한다.
- 통합 앱(pi_app/screen.py)은 이 모듈의 `HEADER`·`MAGIC`·`MAX_JPEG`·`read_exact` 만 import 해 같은 와이어 형식을 쓴다.
  두 프로그램은 같은 TCP 9001 포트를 쓰므로 동시에 하나만 실행한다(PI_APP_README.md).
"""
import argparse
import json
import socket
import struct
import threading
import time
from collections import deque
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlsplit

# HEADER 는 프레임마다 JPEG 앞에 붙는 24바이트 헤더 형식입니다(network byte order).
# 송신기와 바이트 단위로 맞아야 하므로 pi_app/screen.py 도 이 정의를 그대로 import 해 쓴다.
# 필드: magic(4바이트) · seq(u64, 프레임 번호) · sender_ns(u64, 송신 시각 ns) · size(u32, 뒤따르는 JPEG 바이트 수).
HEADER=struct.Struct('!4sQQI')
# MAGIC 은 헤더 맨 앞 4바이트의 고정값입니다.
# 다른 프로그램이 포트에 붙었거나 스트림이 어긋났을 때 바로 끊기 위한 표식이다.
MAGIC=b'GSC1'
# MAX_JPEG 는 한 프레임 JPEG 의 최대 허용 크기(16 MiB)입니다.
# 깨진 헤더의 size 값으로 거대한 버퍼를 잡지 않도록 막는다(1280x720 JPEG 는 훨씬 작다).
MAX_JPEG=16*1024*1024
# FRESH_SEC 는 마지막 프레임을 "현재 화면"으로 인정하는 최대 경과 시간(초)입니다.
# 송신이 멈췄는데 오래된 화면을 최신처럼 보여 주거나 저장하지 않게 한다.
FRESH_SEC=2.0

# HTML 은 `/` 에서 내려주는 단일 실시간 보기 페이지입니다.
# 외부 파일 없이 실행 파일 하나로 동작하게 하려고 문자열로 내장했다.
# 페이지는 /frame.jpg 를 preview_fps 주기로, /status 를 0.5초마다 폴링하고, 저장 버튼은 POST /capture 를 부른다.
HTML='''<!doctype html><html lang="ko"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>거상 TCP 영상</title><style>
body{background:#161a21;color:#eee;font:16px system-ui;margin:0}main{max-width:1100px;margin:auto;padding:20px}h2{margin:0 0 10px}#screen{position:relative;background:#000;aspect-ratio:16/9;display:grid;place-items:center}img{width:100%;height:100%;object-fit:contain}#cover{position:absolute;inset:0;background:#000d;display:grid;place-items:center;color:#ffcd8a}#cover[hidden]{display:none}button{padding:12px 18px;background:#3576d0;color:white;border:0;border-radius:7px;font-size:16px;cursor:pointer}button:disabled{opacity:.5}p{overflow-wrap:anywhere}#info{font-size:14px;color:#bac5d4}
</style></head><body><main><h2>거상 실시간 영상</h2><p id="info">수신 대기 중</p><div id="screen"><img id="img"><div id="cover">영상 수신 대기 중</div></div><p><button id="save" disabled>현재 화면 PNG 저장</button></p><p id="msg"></p></main><script>
const img=document.querySelector('#img'),cover=document.querySelector('#cover'),info=document.querySelector('#info'),save=document.querySelector('#save'),msg=document.querySelector('#msg');let period=1000/15,url=null; async function preview(){try{let r=await fetch('/frame.jpg?t='+Date.now(),{cache:'no-store',signal:AbortSignal.timeout(1800)});if(!r.ok)throw Error('no frame');let b=await r.blob();let u=URL.createObjectURL(b);img.src=u;if(url)URL.revokeObjectURL(url);url=u;cover.hidden=true;save.disabled=false;}catch(e){cover.hidden=false;save.disabled=true;}finally{setTimeout(preview,period);}}async function status(){try{let r=await fetch('/status',{cache:'no-store',signal:AbortSignal.timeout(1800)});let s=await r.json();period=1000/s.preview_fps;info.textContent=s.connected?`수신 ${s.fps.toFixed(1)} FPS | ${s.mbps.toFixed(1)} Mbps | 프레임 ${s.seq} | Pi 수신 후 ${s.age_ms}ms`:'영상 수신 대기 / 중단';if(!s.connected){cover.hidden=false;save.disabled=true;}}catch(e){cover.hidden=false;save.disabled=true;info.textContent='서버 연결 오류';}finally{setTimeout(status,500);}}save.onclick=async()=>{try{let r=await fetch('/capture',{method:'POST'});let s=await r.json();if(!r.ok)throw Error(s.error);msg.textContent='저장 완료: '+s.path;}catch(e){msg.textContent='저장 실패: '+e.message;}};preview();status();</script></body></html>'''


def read_exact(sock,n):
    """read_exact 는 소켓에서 정확히 n 바이트를 받아 bytes 로 돌려줍니다.
    TCP recv 는 요청보다 적게 돌려줄 수 있어, 헤더·본문 경계를 지키려면 다 찰 때까지 반복해야 한다.
    상대가 연결을 닫으면(recv 가 0) EOFError 를 낸다. 소켓 타임아웃이면 socket.timeout(OSError)이 그대로 올라간다.
    """
    data=bytearray(n); view=memoryview(data)
    while view:
        k=sock.recv_into(view)
        if not k: raise EOFError('sender disconnected')
        view=view[k:]
    return bytes(data)


class Receiver:
    """Receiver 는 TCP 로 들어오는 JPEG 프레임을 받아 가장 최근 한 장과 처리량 기록을 보관합니다.
    분석·보기 쪽이 밀려도 오래된 프레임이 쌓이지 않도록 큐 없이 최신 값만 덮어쓴다.
    run() 은 수신 스레드 하나에서 돌고, 나머지 메서드는 HTTP 스레드들이 부르므로 상태는 self.lock 으로 보호한다.
    """
    def __init__(self,host,port):
        """__init__ 은 수신 상태를 초기화하고 listen 소켓을 열어 둡니다.
        생성 시점에 bind 해야 포트 충돌(다른 수신기 실행 중)을 기동 직후 바로 알 수 있다.
        accept 타임아웃 0.5초는 stop 이벤트를 주기적으로 확인하려는 값이다. backlog 1: 송신기는 하나뿐이다.
        """
        self.host,self.port=host,port
        self.lock=threading.Lock(); self.jpeg=None; self.seq=0; self.sender_ns=0; self.arrived=0; self.active=False
        self.history=deque(); self.stop=threading.Event()
        self.listener=socket.socket(socket.AF_INET,socket.SOCK_STREAM)
        self.listener.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)
        self.listener.bind((host,port));self.listener.listen(1);self.listener.settimeout(.5)
    def run(self):
        """run 은 송신기 연결을 받아 프레임을 읽는 루프를 stop 이 설정될 때까지 반복합니다.
        한 번에 한 연결만 처리하며, 연결이 끊기거나 헤더·JPEG 가 깨지면 그 연결만 버리고 다음 연결을 기다린다.
        main() 이 데몬 스레드로 띄운다. listener 가 닫혀 accept 가 OSError 를 내면 루프를 끝낸다.
        """
        while not self.stop.is_set():
            try: conn,addr=self.listener.accept()
            except socket.timeout: continue
            except OSError: break
            print('[CONNECTED]',addr,flush=True)
            with conn:
                # 2초 동안 바이트가 오지 않으면 송신이 멈춘 것으로 보고 끊는다(FRESH_SEC 와 같은 기준).
                conn.settimeout(2)
                # 새 연결은 이전 연결의 화면·처리량을 이어받지 않는다.
                with self.lock:
                    self.active=True;self.jpeg=None;self.arrived=0;self.history.clear()
                try:
                    while not self.stop.is_set():
                        magic,seq,ns,size=HEADER.unpack(read_exact(conn,HEADER.size))
                        if magic!=MAGIC or not 1<=size<=MAX_JPEG: raise ValueError('invalid frame header')
                        jpg=read_exact(conn,size)
                        # JPEG SOI 마커(FF D8)로 시작하지 않으면 스트림이 어긋난 것이다.
                        if not jpg.startswith(b'\xff\xd8'): raise ValueError('invalid JPEG')
                        now=time.monotonic()
                        with self.lock:
                            self.jpeg=jpg;self.seq=seq;self.sender_ns=ns;self.arrived=now
                            # (도착 시각, 바이트 수)를 최근 2초만 남겨 status() 의 FPS·Mbps 계산에 쓴다.
                            self.history.append((now,size))
                            while self.history and now-self.history[0][0]>2: self.history.popleft()
                except (OSError,EOFError,ValueError) as e: print('[DISCONNECTED]',e,flush=True)
                finally:
                    # 끊긴 뒤에는 마지막 화면을 계속 내주지 않도록 비운다.
                    with self.lock: self.active=False; self.jpeg=None; self.history.clear()
    def fresh(self):
        """fresh 는 현재 연결이 살아 있고 마지막 프레임이 FRESH_SEC 이내인지 돌려줍니다.
        연결은 유지되는데 송신만 멈춘 경우에도 오래된 화면을 최신으로 쓰지 않으려는 검사다.
        자체적으로 락을 잡지 않으므로 호출자가 self.lock 을 쥔 상태에서 불러야 한다.
        """
        return self.active and self.jpeg is not None and time.monotonic()-self.arrived<FRESH_SEC
    def latest_jpeg(self):
        """latest_jpeg 는 신선한 최신 JPEG 바이트를, 없으면 None 을 돌려줍니다.
        HTTP 스레드가 디코딩 없이 그대로 내려보낼 수 있게 원본 바이트를 준다(bytes 라 복사 없이 공유해도 안전하다).
        """
        with self.lock: return self.jpeg if self.fresh() else None
    def get_latest_frame(self):
        """get_latest_frame 는 최신 프레임을 OpenCV BGR 배열로 디코딩해 돌려주고, 없으면 None 을 돌려줍니다.
        OpenCV·AI 연동용 진입점으로, 오래된 프레임을 큐에 쌓지 않고 항상 가장 최근 한 장만 준다.
        cv2·numpy 는 페이지만 볼 때 필요 없으므로 여기서 늦게 import 한다. 디코딩은 락 밖에서 한다.
        """
        jpg=self.latest_jpeg()
        if jpg is None: return None
        import cv2,numpy as np
        return cv2.imdecode(np.frombuffer(jpg,dtype=np.uint8),cv2.IMREAD_COLOR)
    def status(self):
        """status 는 연결 여부·프레임 번호·지연·최근 2초 FPS·Mbps 를 dict 로 돌려줍니다.
        웹 페이지가 0.5초마다 표시하는 값으로, 송신이 멈췄는지와 대역폭을 한눈에 보게 한다.
        age_ms 는 Pi 가 받은 뒤 지난 시간(ms)이다. 계산 구간은 최소 0.2초로 잡아 첫 프레임 직후 FPS 가 튀지 않게 한다.
        """
        with self.lock:
            active=self.fresh(); now=time.monotonic()
            hist=[(t,n) for t,n in self.history if now-t<=2] if active else []
            elapsed=max(.2,now-hist[0][0]) if hist else 1
            return dict(connected=active,seq=self.seq,age_ms=round((now-self.arrived)*1000) if active else None,
                        sender_time_ns=self.sender_ns if active else None,fps=round(len(hist)/elapsed,1),mbps=round(sum(n for t,n in hist)*8/elapsed/1e6,2))


class Handler(BaseHTTPRequestHandler):
    """Handler 는 실시간 보기 페이지의 HTTP 요청을 처리합니다.
    수신 상태는 server 객체에 main() 이 붙여 둔 receiver·preview_fps·save_dir 로 얻는다(ThreadingHTTPServer 라 요청마다 스레드).
    """
    def respond(self,code,data,ctype):
        """respond 는 상태 코드·본문·Content-Type 으로 응답을 씁니다.
        모든 응답에 no-store 를 붙여 브라우저가 이전 프레임·상태를 캐시해 보여 주지 않게 한다.
        """
        self.send_response(code);self.send_header('Content-Type',ctype);self.send_header('Content-Length',str(len(data)));self.send_header('Cache-Control','no-store');self.end_headers();self.wfile.write(data)
    # json 은 obj 를 UTF-8 JSON 으로 직렬화해 응답합니다.
    # 한국어 오류 문구가 \uXXXX 로 깨지지 않도록 ensure_ascii=False 로 쓴다.
    def json(self,code,obj): self.respond(code,json.dumps(obj,ensure_ascii=False).encode(),'application/json; charset=utf-8')
    def do_GET(self):
        """do_GET 은 페이지(/), 상태(/status), 최신 프레임(/frame.jpg)을 돌려줍니다.
        신선한 프레임이 없으면 503 을 줘서 페이지가 "수신 대기" 덮개를 띄우게 한다.
        """
        path=urlsplit(self.path).path
        if path=='/':self.respond(200,HTML.encode(),'text/html; charset=utf-8')
        elif path=='/status':self.json(200,dict(self.server.receiver.status(),preview_fps=self.server.preview_fps))
        elif path=='/frame.jpg':
            jpg=self.server.receiver.latest_jpeg()
            self.respond(200,jpg,'image/jpeg') if jpg else self.json(503,{'error':'no fresh frame'})
        else:self.json(404,{'error':'not found'})
    def do_POST(self):
        """do_POST 는 /capture 요청에 현재 화면을 save_dir 에 PNG 로 저장하고 경로를 돌려줍니다.
        JPEG 를 그대로 두지 않고 PNG 로 다시 인코딩해, 분석 샘플로 쓸 때 추가 손실 압축이 생기지 않게 한다.
        현재 화면이 없으면 409, 그 밖의 실패는 500 과 오류 문구를 준다. 파일 이름은 로컬 시각(마이크로초)이다.
        """
        if urlsplit(self.path).path!='/capture': return self.json(404,{'error':'not found'})
        try:
            import cv2
            frame=self.server.receiver.get_latest_frame()
            if frame is None: return self.json(409,{'error':'현재 수신 영상 없음'})
            directory=self.server.save_dir; directory.mkdir(parents=True,exist_ok=True)
            path=directory/('gersang_'+datetime.now().strftime('%Y%m%d_%H%M%S_%f')+'.png')
            ok,buf=cv2.imencode('.png',frame)
            if not ok: raise RuntimeError('PNG encode failed')
            path.write_bytes(buf.tobytes());print('[SAVE]',path,flush=True); self.json(200,{'path':str(path)})
        except Exception as e:self.json(500,{'error':str(e)})
    # log_message 는 요청마다 남는 기본 접근 로그를 끕니다.
    # 페이지가 초당 수십 번 폴링하므로 그대로 두면 콘솔이 접근 로그로 덮인다.
    def log_message(self,*args): pass


def main():
    """main 은 명령줄 인자를 읽어 수신 스레드와 HTTP 서버를 띄우고, 종료 시 둘을 정리합니다.
    HTTP 서버를 메인 스레드에서 돌리고 수신은 데몬 스레드로 둬 Ctrl+C 한 번으로 함께 멈추게 한다.
    기본 주소 10.42.1.1 은 Pi 의 노트북 연결 주소이고, 영상은 TCP 9001, 페이지는 8080 이다.
    """
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--host',default='10.42.1.1');p.add_argument('--port',type=int,default=9001)
    p.add_argument('--web-port',type=int,default=8080);p.add_argument('--preview-fps',type=int,default=15)
    p.add_argument('--save-dir',type=Path,default=Path.home()/'gersang_captures')
    a=p.parse_args()
    if not 1<=a.preview_fps<=30:p.error('preview fps 1..30')
    receiver=Receiver(a.host,a.port)
    server=ThreadingHTTPServer((a.host,a.web_port),Handler)
    server.receiver=receiver;server.preview_fps=a.preview_fps;server.save_dir=a.save_dir.expanduser().resolve()
    threading.Thread(target=receiver.run,daemon=True).start()
    print(f'[LISTEN] TCP {a.host}:{a.port}\n[VIEW] http://{a.host}:{a.web_port}\n[SAVE] {server.save_dir}',flush=True)
    try:server.serve_forever()
    except KeyboardInterrupt: pass
    finally:receiver.stop.set();receiver.listener.close();server.server_close()

if __name__=='__main__':main()
