"""Tk desktop shell; hardware and packet workers only communicate by queue."""
import queue
import sys
import time
import threading
from io import BytesIO
import tkinter as tk
from pathlib import Path
from tkinter import ttk, messagebox
from .battle_input_editor import BattleInputEditor
from .decision import DecisionRuntime
from .screen import ScreenFeed
from .services import CaptureService, BluetoothService
from .sequence_editor import SequenceButtons
from . import __version__


class LogTee:
    def __init__(self, original, events):
        self.original,self.events=original,events
    def write(self,text):
        if self.original: self.original.write(text)
        if text.strip(): self.events.put(('log',text.strip()))
        return len(text)
    def flush(self):
        if self.original: self.original.flush()


class Application:
    def __init__(self,root):
        self.root=root
        root.title(f'Pi 실시간 패킷 · BLE 컨트롤러 v{__version__}'); root.geometry('1060x820')
        self.events=queue.Queue()
        self.original_stdout=sys.stdout; self.original_stderr=sys.stderr
        sys.stdout=LogTee(sys.stdout,self.events); sys.stderr=LogTee(sys.stderr,self.events)
        self.capture = CaptureService(self.events)
        self.bluetooth = BluetoothService(self.events)
        self.closing = False
        self.last_phase = None
        self.config = Path.home()/'.config'/'pi-packet'
        self.config.mkdir(parents=True, exist_ok=True)
        self.log_dir = Path(__file__).resolve().parents[1]/'logs'
        self.log_dir.mkdir(parents=True, exist_ok=True)
        self.log_file = (self.log_dir/'application.log').open('a', encoding='utf-8', buffering=1)
        self.decision = DecisionRuntime(self.config, self.log_dir, self.events, self.bluetooth, self.log)
        self.status=tk.StringVar(); ttk.Label(root,textvariable=self.status,padding=8).pack(anchor='w')
        actions=ttk.Frame(root,padding=6); actions.pack(fill='x')
        self.toggle=ttk.Button(actions,text='자동 우클릭 켜기',command=self.toggle_hunt); self.toggle.pack(side='left')
        ttk.Button(actions,text='전체 입력 중단',command=self.stop_inputs).pack(side='left',padx=4)
        self.reason=tk.StringVar(value='좌표 보정 후 자동 우클릭을 켜세요.')
        ttk.Label(actions,textvariable=self.reason,wraplength=700).pack(side='left',padx=6)
        tabs=ttk.Notebook(root); tabs.pack(fill='both',expand=True,padx=8)
        connection = ttk.Frame(tabs, padding=8)
        tabs.add(connection, text='연결')
        adapter = ttk.LabelFrame(connection, text='어댑터 연결', padding=8)
        adapter.pack(fill='x', pady=4)
        bar=ttk.Frame(adapter); bar.pack(fill='x')
        self.adapter=tk.StringVar(); self.server=tk.StringVar()
        self.adapters=ttk.Combobox(bar,textvariable=self.adapter,width=34,state='readonly'); self.adapters.pack(side='left')
        ttk.Button(bar,text='어댑터 목록',command=self.capture.adapters).pack(side='left')
        ttk.Entry(bar,textvariable=self.server,width=16).pack(side='left',padx=4)
        ttk.Button(bar,text='캡처 시작',command=self.start_capture).pack(side='left')
        ttk.Button(bar,text='캡처 중지',command=self.stop_capture).pack(side='left')
        ttk.Button(bar, text='현재 패킷저장', command=lambda: self.guarded(self.save_current_packets)).pack(side='left', padx=4)
        self.capture_text = tk.StringVar(value='캡처 중지됨')
        ttk.Label(bar, textvariable=self.capture_text).pack(side='left', padx=8)
        ttk.Label(adapter,text='서버 IPv4는 선택 사항 · Pi의 노트북 연결 Ethernet(eth0)을 선택 · 캡처 시작 후 게임 접속',padding=4).pack(anchor='w')
        blebar=ttk.LabelFrame(connection,text='블루투스',padding=8); blebar.pack(fill='x',pady=4)
        ttk.Button(blebar,text='블루투스 연결 / 광고',command=lambda:self.bluetooth.commands.put('start')).pack(side='left')
        ttk.Button(blebar,text='블루투스 해제',command=self.disconnect).pack(side='left')
        ttk.Button(blebar,text='마우스 테스트 (960,540)',command=self.test_mouse).pack(side='left',padx=4)
        self.ble_text=tk.StringVar(value='BLE 꺼짐'); ttk.Label(blebar,textvariable=self.ble_text).pack(side='left',padx=8)
        self.feed = ScreenFeed(self.decision.frames)
        self.bluetooth.cursor_check = self.feed.confirm_cursor
        self.screen_mode = tk.StringVar(value='자동')
        self.screen_detail = tk.StringVar()
        self.shot = 0
        threading.Thread(target=self.feed.run, daemon=True).start()
        video = ttk.LabelFrame(connection, text='노트북 모니터 연결', padding=8)
        video.pack(fill='x', pady=4)
        controls = ttk.Frame(video)
        controls.pack(anchor='w')
        ttk.Combobox(controls, textvariable=self.screen_mode, state='readonly',
                     values=('자동','20 FPS','사진 한 장','무시'), width=12).pack(side='left')
        ttk.Button(controls, text='한 장 요청', command=self.request_shot).pack(side='left')
        ttk.Button(controls, text='수신 화면 보기', command=lambda: self.guarded(self.show_frame)).pack(side='left')
        ttk.Label(video, textvariable=self.screen_detail).pack(anchor='w', pady=4)
        calibration=ttk.Frame(tabs,padding=6); tabs.add(calibration,text='보정')
        sequences=SequenceButtons(tabs,self.config/'sequence_buttons.json',self.run_sequence,self.stop_inputs,self.guarded)
        tabs.add(sequences,text='시퀀스')
        battle = ttk.Frame(tabs, padding=8)
        tabs.add(battle, text='전투')
        self.battle_detail = tk.StringVar(value='전투 패턴 대기')
        ttk.Label(battle, textvariable=self.battle_detail).pack(anchor='w')
        BattleInputEditor(battle, self.decision.battle_inputs, self.log).pack(anchor='w', pady=5)
        actions = ttk.Frame(battle)
        actions.pack(anchor='w', pady=6)
        ttk.Label(actions,text='최소 포만감(0=검사 끔)').pack(side='left')
        self.satiety=tk.StringVar(value='0'); ttk.Entry(actions,textvariable=self.satiety,width=6).pack(side='left')
        for label, flag in [('귓속말 확인 시작/완료','checking_whisper'), ('본캐 사망/부활','dead')]:
            ttk.Button(battle, text=label, command=lambda f=flag: setattr(self.decision.state, f, not getattr(self.decision.state, f))).pack(anchor='w')
        ttk.Label(calibration,text='캐릭터 화면 위치 (960,540) · 게임 좌상단 (240,0) · 좌우 레터박스 제외 X=240~1680\n기록하기 → 좌상단 우클릭 → 도착 후 이동 종료 → 자유롭게 재배치. 기록 3~4개를 모은 뒤 보정하기.').pack(anchor='w')
        cornerbar=ttk.Frame(calibration); cornerbar.pack(fill='x',pady=4)
        for label,fn in [('좌상단 기록하기',self.start_corner),('이동 종료',self.finish_corner),('기록 바탕으로 보정하기',self.apply_corner),('현재 기록 취소',self.cancel_corner),('선택 기록 삭제',self.delete_corner_record),('기록 전체 삭제',self.clear_corner_records)]:
            ttk.Button(cornerbar,text=label,command=fn).pack(side='left',padx=2)
        self.corner_info=tk.StringVar(value=f'저장된 이동 기록 {len(self.decision.corner.records)}개')
        ttk.Label(calibration,textvariable=self.corner_info,wraplength=1000).pack(anchor='w')
        self.record_table=ttk.Treeview(calibration,columns=('start','end','delta'),show='headings',height=3)
        for col,label in [('start','출발 게임 좌표'),('end','이동 후 게임 좌표'),('delta','이동량 (dx,dy)')]:
            self.record_table.heading(col,text=label)
        self.record_table.pack(fill='x',pady=4)
        self.refresh_corner_records()
        self.entities=ttk.Treeview(calibration,columns=('type','world','delta','screen','age','eligibility'),height=5)
        self.entities.heading('#0',text='객체 ID'); self.entities.column('#0',width=100)
        for col,label in [('type','종류'),('world','게임 좌표'),('delta','내 위치 기준'),('screen','예상 화면 좌표')]:
            self.entities.heading(col,text=label); self.entities.column(col,width=165)
        self.entities.heading('age',text='좌표 수신 경과'); self.entities.column('age',width=110)
        self.entities.heading('eligibility',text='자동 클릭 판정'); self.entities.column('eligibility',width=220)
        entity_scroll=ttk.Scrollbar(calibration,orient='horizontal',command=self.entities.xview)
        self.entities.configure(xscrollcommand=entity_scroll.set)
        self.entities.pack(fill='both',expand=True)
        entity_scroll.pack(fill='x')
        form=ttk.Frame(calibration); form.pack(fill='x',pady=4)
        self.offset=tk.StringVar(value=str(self.decision.mapping.y_offset))
        for label,var,width in [('우클릭 출력 Y 보정(픽셀, 아래 + / 관찰값 -60~-100)',self.offset,6)]:
            ttk.Label(form,text=label).pack(side='left'); ttk.Entry(form,textvariable=var,width=width).pack(side='left',padx=3)
        tools=ttk.Frame(calibration); tools.pack(fill='x')
        for label,fn in [('우클릭 Y 보정 저장',self.save_click_offset),('보정 초기화',self.reset_mapping),('선택 객체로 마우스 이동',self.preview)]:
            ttk.Button(tools,text=label,command=fn).pack(side='left',padx=2)
        self.mapping_info=tk.StringVar(); ttk.Label(calibration,textvariable=self.mapping_info).pack(anchor='w')
        logs=ttk.Frame(root); logs.pack(fill='both',padx=8,pady=4)
        self.logs=tk.Text(logs,height=7,state='disabled'); self.logs.pack(fill='both',expand=True)
        root.protocol('WM_DELETE_WINDOW',self.close)
        self.log(f'앱 v{__version__} · 실행 소스 {Path(__file__).resolve()} · 몬스터 보정 단위: 화면 픽셀')
        self.log(f'앱 로그 저장 위치 · {self.log_dir}')
        self.capture.adapters(); root.after(100,self.poll)

    def log(self,text):
        line=f'{time.strftime("%H:%M:%S")} {text}\n'
        self.log_file.write(line)
        self.logs.configure(state='normal'); self.logs.insert('end',line)
        if int(self.logs.index('end-1c').split('.')[0])>600: self.logs.delete('1.0','100.0')
        self.logs.see('end'); self.logs.configure(state='disabled')

    def guarded(self,action):
        try: return action()
        except Exception as error: self.log(str(error)); messagebox.showerror('오류',str(error)); return None

    def start_capture(self):
        def action():
            if not self.adapter.get(): raise ValueError('어댑터를 선택하세요.')
            self.capture.start(self.adapter.get().split('.',1)[0],self.server.get().strip())
            self.decision.start_capture()
            self.log('실시간 캡처 시작. 이미 접속 중이면 재접속하여 TCP 시작과 캐릭터 상태를 수집하세요.')
        self.guarded(action)

    def stop_capture(self):
        self.cancel_corner()
        self.stop_inputs(); self.decision.state.capturing=False; self.capture.stop()

    def save_current_packets(self):
        path, count = self.capture.save_recent_packets(self.log_dir/'packet_snapshots')
        self.log(f'최근 패킷 {count}개 저장 · {path}')

    def stop_inputs(self):
        self.decision.stop_inputs()
        self.toggle.configure(text='자동 우클릭 켜기'); self.reason.set('입력 중단')

    def disconnect(self):
        self.stop_inputs(); self.decision.ble_status={}; self.bluetooth.commands.put('stop')

    def toggle_hunt(self):
        if self.decision.hunter.enabled:
            self.stop_inputs(); return
        def action():
            self.decision.start_hunting(int(self.satiety.get()))
            self.toggle.configure(text='자동 우클릭 끄기'); self.log('자동 우클릭 켜짐 · 전투 종료 후에도 유지')
        self.guarded(action)

    def test_mouse(self):
        def action():
            self.run_sequence([{'goto':{'x':960,'y':540}}])
            self.log('마우스 테스트 전송: 노트북 포인터가 (960,540)으로 이동했는지 확인하세요. 클릭은 보내지 않습니다.')
        self.guarded(action)

    def settings(self):
        import math
        offset=float(self.offset.get()); viewport=[240,0,1680,1080]
        if not math.isfinite(offset): raise ValueError('Y 보정은 유한한 숫자여야 합니다.')
        if len(viewport)!=4 or not (0<=viewport[0]<viewport[2]<=1920 and 0<=viewport[1]<viewport[3]<=1080): raise ValueError('게임 영역 범위를 확인하세요.')
        return offset,viewport

    def start_corner(self):
        def action():
            self.decision.start_corner()
            self.corner_info.set(self.decision.corner.message)
            self.log('1회 기록 시작 · 게임 좌상단 (240,0)을 우클릭하고 실제 도착 후 이동 종료를 누르세요.')
        self.guarded(action)

    def finish_corner(self):
        def action():
            self.decision.finish_corner()
            self.refresh_corner_records()
            self.corner_info.set(self.decision.corner.message)
            item=self.decision.corner.records[-1]
            self.log(f'이동 종료 · 내 ID {self.decision.state.world.player} · {item["start"]} → {item["end"]} 저장 ({len(self.decision.corner.records)}개)')
        self.guarded(action)

    def cancel_corner(self):
        self.decision.corner.cancel()
        self.corner_info.set(self.decision.corner.message)

    def refresh_corner_records(self):
        self.record_table.delete(*self.record_table.get_children())
        for i,record in enumerate(self.decision.corner.records):
            a,b=record['start'],record['end']
            self.record_table.insert('','end',iid=str(i),values=(str(tuple(a)),str(tuple(b)),str((b[0]-a[0],b[1]-a[1]))))

    def delete_corner_record(self):
        selected=self.record_table.selection()
        if selected:
            self.decision.corner.records.pop(int(selected[0])); self.decision.corner.save(self.decision.records_path)
            self.refresh_corner_records(); self.corner_info.set(f'저장된 이동 기록 {len(self.decision.corner.records)}개')

    def clear_corner_records(self):
        self.cancel_corner(); self.decision.corner.records.clear(); self.decision.corner.save(self.decision.records_path)
        self.refresh_corner_records(); self.corner_info.set('이동 기록 전체 삭제됨')

    def apply_corner(self):
        def action():
            self.decision.apply_corner()
            self.corner_info.set(f'이동 기록 {len(self.decision.corner.records)}개로 보정 적용 · 이동 미리보기로 확인하세요.')
            self.log('좌상단 보정 적용 완료 (도착 위치 기반 추정값)')
        self.guarded(action)

    def save_click_offset(self):
        def action():
            offset,_=self.settings()
            self.decision.set_click_offset(offset)
            self.log(f'우클릭 출력 Y 보정 {offset:+g}픽셀 저장 · 매핑 계수는 변경하지 않음')
        self.guarded(action)

    def reset_mapping(self):
        self.decision.reset_mapping()
        self.corner_info.set(self.decision.corner.message)
        self.offset.set('-80')

    def preview(self):
        def action():
            selection = self.entities.selection()
            if not selection:
                raise ValueError('객체를 먼저 선택하세요.')
            self.decision.preview_target(int(selection[0]))
        self.guarded(action)

    def run_sequence(self, sequence):
        self.decision.run_sequence(sequence)

    def request_shot(self):
        self.shot += 1
        self.screen_mode.set('사진 한 장')

    def show_frame(self):
        from PIL import Image, ImageTk
        _, latest = self.decision.frames.snapshot()
        if not latest or not latest[1]:
            raise ValueError('수신 화면을 기다려 주세요.')
        frame = Image.open(BytesIO(latest[1]))
        frame.thumbnail((960,540))
        popup = tk.Toplevel(self.root)
        popup.title('수신 화면')
        photo = ImageTk.PhotoImage(frame)
        label = ttk.Label(popup, image=photo)
        label.image = photo
        label.pack()

    def refresh(self):
        w=self.decision.state.world; own=w.entities.get(w.player)
        stage, reason, connection, rate = self.decision.advance_video(self.screen_mode.get(), self.shot)
        self.battle_detail.set(self.decision.battle_detail)
        self.screen_detail.set(f'영상 · {connection} | 요청 · {rate if rate > 1 else "한 장" if rate else "무시"}')
        self.capture_text.set('캡처 중' if self.decision.state.capturing else '캡처 중지됨')
        header = ' '.join(part for part in (f'[{stage}]', self.decision.state.rejection_notice_tag(), reason) if part)
        self.status.set(f'{header} | 캐릭터 {w.player} | 위치 {None if not own else (own.x,own.y)} | 포만감 {w.satiety} | 맵 {w.map_name}')
        if stage != self.last_phase: self.log(f'캐릭터 상태 → {stage} {reason}'); self.last_phase=stage
        ble = self.decision.ble_status
        cpu = ble.get('io_cpu')
        self.ble_text.set(f'광고 {bool(ble.get("running"))} · 마우스 {bool(ble.get("absolute_mouse"))} '
                          f'· 키보드 {bool(ble.get("keyboard"))} · 입력 CPU {cpu if cpu is not None else "대기"}')
        self.mapping_info.set(f'보정 {"완료 · 좌상단 이동 기반 추정" if self.decision.mapping.x_coeff and self.decision.mapping.method=="corner_estimate" else "완료" if self.decision.mapping.x_coeff else "필요"}')
        existing=set(self.entities.get_children()); now=time.time()
        for ident, values in self.decision.entity_rows(now):
            key = str(ident)
            if key in existing: self.entities.item(key,values=values); existing.remove(key)
            else: self.entities.insert('','end',iid=key,text=f'{ident:04X}',values=values)
        for key in existing: self.entities.delete(key)

    def poll(self):
        for _ in range(1000):
            try: kind,value=self.events.get_nowait()
            except queue.Empty: break
            if kind=='log': self.log(value)
            elif kind=='adapters':
                self.adapters['values']=value
                if value and self.adapter.get() not in value:
                    self.adapter.set(next((v for v in value if 'eth0' in v),value[0]))
            elif kind=='record':
                generation,record=value
                if generation==self.capture.generation and self.decision.state.capturing:
                    self.decision.apply_record(record)
            elif kind=='ble': self.decision.ble_status=value
            elif kind=='capture_end' and value==self.capture.generation:
                self.capture.control=None; self.cancel_corner(); self.stop_inputs(); self.decision.state.capturing=False; self.log('캡처 종료')
            elif kind=='connection_end':
                generation,peer=value
                if generation==self.capture.generation and peer==self.decision.state.peer:
                    self.decision.state.connection_closed=True; self.stop_inputs(); self.cancel_corner(); self.log('게임 TCP 연결 종료')
            elif kind=='ble_closed' and self.closing:
                self.finish_close(); return
        corner_was_active = self.decision.corner.active
        message = self.decision.advance()
        if corner_was_active:
            self.corner_info.set(self.decision.corner.message)
        self.toggle.configure(text='자동 우클릭 끄기' if self.decision.hunter.enabled else '자동 우클릭 켜기')
        if self.decision.rejection_paused:
            self.reason.set('전투 거절 14 · 게임에서 직접 확인한 뒤 자동 우클릭을 다시 켜세요.')
        elif self.decision.hunter.enabled or message:
            self.reason.set(self.decision.hunter.reason)
        self.refresh()
        delay_ms = 12 if self.decision.state.world.battle else 25 if self.decision.hunter.enabled else 100
        self.root.after(delay_ms, self.poll)

    def close(self):
        if self.closing: return
        self.closing = self.decision.closing = True; self.stop_capture(); self.bluetooth.commands.put('quit')
        self.feed.stop.set()
        self.log('입력 해제 및 Bluetooth 종료 중…'); self.root.after(30000,self.finish_close)

    def finish_close(self):
        self.decision.close_logs()
        sys.stdout=self.original_stdout; sys.stderr=self.original_stderr
        self.log_file.close(); self.root.destroy()
