#!/usr/bin/env python3
"""Pi TCP/JPEG receiver with a local live-view page and PNG save button."""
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

HEADER=struct.Struct('!4sQQI')
MAGIC=b'GSC1'
MAX_JPEG=16*1024*1024
FRESH_SEC=2.0

HTML='''<!doctype html><html lang="ko"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>거상 TCP 영상</title><style>
body{background:#161a21;color:#eee;font:16px system-ui;margin:0}main{max-width:1100px;margin:auto;padding:20px}h2{margin:0 0 10px}#screen{position:relative;background:#000;aspect-ratio:16/9;display:grid;place-items:center}img{width:100%;height:100%;object-fit:contain}#cover{position:absolute;inset:0;background:#000d;display:grid;place-items:center;color:#ffcd8a}#cover[hidden]{display:none}button{padding:12px 18px;background:#3576d0;color:white;border:0;border-radius:7px;font-size:16px;cursor:pointer}button:disabled{opacity:.5}p{overflow-wrap:anywhere}#info{font-size:14px;color:#bac5d4}
</style></head><body><main><h2>거상 실시간 영상</h2><p id="info">수신 대기 중</p><div id="screen"><img id="img"><div id="cover">영상 수신 대기 중</div></div><p><button id="save" disabled>현재 화면 PNG 저장</button></p><p id="msg"></p></main><script>
const img=document.querySelector('#img'),cover=document.querySelector('#cover'),info=document.querySelector('#info'),save=document.querySelector('#save'),msg=document.querySelector('#msg');let period=1000/15,url=null; async function preview(){try{let r=await fetch('/frame.jpg?t='+Date.now(),{cache:'no-store',signal:AbortSignal.timeout(1800)});if(!r.ok)throw Error('no frame');let b=await r.blob();let u=URL.createObjectURL(b);img.src=u;if(url)URL.revokeObjectURL(url);url=u;cover.hidden=true;save.disabled=false;}catch(e){cover.hidden=false;save.disabled=true;}finally{setTimeout(preview,period);}}async function status(){try{let r=await fetch('/status',{cache:'no-store',signal:AbortSignal.timeout(1800)});let s=await r.json();period=1000/s.preview_fps;info.textContent=s.connected?`수신 ${s.fps.toFixed(1)} FPS | ${s.mbps.toFixed(1)} Mbps | 프레임 ${s.seq} | Pi 수신 후 ${s.age_ms}ms`:'영상 수신 대기 / 중단';if(!s.connected){cover.hidden=false;save.disabled=true;}}catch(e){cover.hidden=false;save.disabled=true;info.textContent='서버 연결 오류';}finally{setTimeout(status,500);}}save.onclick=async()=>{try{let r=await fetch('/capture',{method:'POST'});let s=await r.json();if(!r.ok)throw Error(s.error);msg.textContent='저장 완료: '+s.path;}catch(e){msg.textContent='저장 실패: '+e.message;}};preview();status();</script></body></html>'''


def read_exact(sock,n):
    data=bytearray(n); view=memoryview(data)
    while view:
        k=sock.recv_into(view)
        if not k: raise EOFError('sender disconnected')
        view=view[k:]
    return bytes(data)


class Receiver:
    def __init__(self,host,port):
        self.host,self.port=host,port
        self.lock=threading.Lock(); self.jpeg=None; self.seq=0; self.sender_ns=0; self.arrived=0; self.active=False
        self.history=deque(); self.stop=threading.Event()
        self.listener=socket.socket(socket.AF_INET,socket.SOCK_STREAM)
        self.listener.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)
        self.listener.bind((host,port));self.listener.listen(1);self.listener.settimeout(.5)
    def run(self):
        while not self.stop.is_set():
            try: conn,addr=self.listener.accept()
            except socket.timeout: continue
            except OSError: break
            print('[CONNECTED]',addr,flush=True)
            with conn:
                conn.settimeout(2)
                with self.lock:
                    self.active=True;self.jpeg=None;self.arrived=0;self.history.clear()
                try:
                    while not self.stop.is_set():
                        magic,seq,ns,size=HEADER.unpack(read_exact(conn,HEADER.size))
                        if magic!=MAGIC or not 1<=size<=MAX_JPEG: raise ValueError('invalid frame header')
                        jpg=read_exact(conn,size)
                        if not jpg.startswith(b'\xff\xd8'): raise ValueError('invalid JPEG')
                        now=time.monotonic()
                        with self.lock:
                            self.jpeg=jpg;self.seq=seq;self.sender_ns=ns;self.arrived=now
                            self.history.append((now,size))
                            while self.history and now-self.history[0][0]>2: self.history.popleft()
                except (OSError,EOFError,ValueError) as e: print('[DISCONNECTED]',e,flush=True)
                finally:
                    with self.lock: self.active=False; self.jpeg=None; self.history.clear()
    def fresh(self):
        return self.active and self.jpeg is not None and time.monotonic()-self.arrived<FRESH_SEC
    def latest_jpeg(self):
        with self.lock: return self.jpeg if self.fresh() else None
    def get_latest_frame(self):
        """For OpenCV/AI integration: latest BGR array or None; never queues old frames."""
        jpg=self.latest_jpeg()
        if jpg is None: return None
        import cv2,numpy as np
        return cv2.imdecode(np.frombuffer(jpg,dtype=np.uint8),cv2.IMREAD_COLOR)
    def status(self):
        with self.lock:
            active=self.fresh(); now=time.monotonic()
            hist=[(t,n) for t,n in self.history if now-t<=2] if active else []
            elapsed=max(.2,now-hist[0][0]) if hist else 1
            return dict(connected=active,seq=self.seq,age_ms=round((now-self.arrived)*1000) if active else None,
                        sender_time_ns=self.sender_ns if active else None,fps=round(len(hist)/elapsed,1),mbps=round(sum(n for t,n in hist)*8/elapsed/1e6,2))


class Handler(BaseHTTPRequestHandler):
    def respond(self,code,data,ctype):
        self.send_response(code);self.send_header('Content-Type',ctype);self.send_header('Content-Length',str(len(data)));self.send_header('Cache-Control','no-store');self.end_headers();self.wfile.write(data)
    def json(self,code,obj): self.respond(code,json.dumps(obj,ensure_ascii=False).encode(),'application/json; charset=utf-8')
    def do_GET(self):
        path=urlsplit(self.path).path
        if path=='/':self.respond(200,HTML.encode(),'text/html; charset=utf-8')
        elif path=='/status':self.json(200,dict(self.server.receiver.status(),preview_fps=self.server.preview_fps))
        elif path=='/frame.jpg':
            jpg=self.server.receiver.latest_jpeg()
            self.respond(200,jpg,'image/jpeg') if jpg else self.json(503,{'error':'no fresh frame'})
        else:self.json(404,{'error':'not found'})
    def do_POST(self):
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
    def log_message(self,*args): pass


def main():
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
