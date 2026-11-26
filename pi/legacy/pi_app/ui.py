"""Tk 데스크톱 화면입니다. 하드웨어·패킷 작업 스레드와는 큐로만 주고받습니다.

계층: UI. run_pi_app.py 가 Application 을 만들고 Tk mainloop 를 돌립니다.
- 만드는 것: services.CaptureService(캡처)·BluetoothService(HID), decision.DecisionRuntime(판단), screen.ScreenFeed(노트북 JPEG 수신 스레드),
  sequence_editor.SequenceButtons·battle_input_editor.BattleInputEditor(편집 탭).
- 흐름: 작업 스레드가 events 큐에 (종류, 값) 을 넣으면 poll 이 Tk 스레드에서 꺼내 DecisionRuntime 에 넘기고,
  같은 poll 안에서 DecisionRuntime.advance(자동 입력 판단)와 refresh(화면 갱신)를 부릅니다. 판단은 이 주기에만 진행됩니다.
Tk 위젯은 메인 스레드에서만 만질 수 있어, 다른 스레드의 로그·결과도 모두 큐를 거칩니다.
"""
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
    """LogTee 는 stdout/stderr 에 쓴 내용을 원래 스트림과 UI 로그 큐 양쪽으로 보냅니다.
    작업 스레드의 print·경고·처리되지 않은 예외 출력도 앱 로그 창과 application.log 에 남기려고 씁니다.
    write 는 어느 스레드에서든 불릴 수 있으며, queue.Queue 가 스레드 안전해 그대로 넣습니다.
    """

    def __init__(self, original, events):
        """__init__ 은 원래 스트림과 이벤트 큐를 기억합니다.
        original 이 None 일 수 있어(pythonw 등 콘솔 없는 실행으로 보임) 이후 메서드가 None 을 검사합니다.
        """
        self.original,self.events=original,events
    def write(self,text):
        """write 는 text 를 원래 스트림에 쓰고, 공백이 아니면 앞뒤 공백을 뗀 한 줄을 ('log', …) 로 큐에 넣습니다.
        print 는 본문과 줄바꿈을 따로 write 하므로 빈 조각을 버려야 로그 창에 빈 줄이 쌓이지 않습니다.
        """
        if self.original: self.original.write(text)
        if text.strip(): self.events.put(('log',text.strip()))
        return len(text)
    def flush(self):
        """flush 는 원래 스트림만 비웁니다.
        큐 쪽은 버퍼가 없고, flush 가 없으면 sys.stdout 을 쓰는 라이브러리가 AttributeError 를 냅니다.
        """
        if self.original: self.original.flush()


class Application:
    """Application 은 메인 창의 탭(연결·보정·시퀀스·전투)을 만들고 이벤트 큐 폴링으로 앱 전체를 진행시킵니다.
    UI 는 설정과 사용자 입력을 DecisionRuntime 에 넘기고 상태를 표시할 뿐, 판단 로직은 DecisionRuntime·Hunter 에 둡니다.
    모든 메서드는 Tk 스레드에서 불립니다.
    """

    def __init__(self,root):
        """__init__ 은 서비스·판단 런타임을 만들고 위젯을 배치한 뒤 100ms 뒤 첫 poll 을 예약합니다.
        stdout/stderr 를 LogTee 로 바꿔 이후 모든 출력이 로그 창과 pi/logs/application.log 에 남게 합니다(close 때 원래대로 돌림).
        설정은 ~/.config/pi-packet, 로그는 pi/logs 에 둡니다.
        """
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
        # buffering=1: 줄 단위로 바로 써서 앱이 비정상 종료돼도 마지막 로그가 파일에 남게 한다.
        self.log_file = (self.log_dir/'application.log').open('a', encoding='utf-8', buffering=1)
        self.decision = DecisionRuntime(self.config, self.log_dir, self.events, self.bluetooth, self.log)
        self.status=tk.StringVar(); ttk.Label(root,textvariable=self.status,padding=8).pack(anchor='w')
        actions=ttk.Frame(root,padding=6); actions.pack(fill='x')
        self.toggle=ttk.Button(actions,text='자동 우클릭 켜기',command=self.toggle_hunt); self.toggle.pack(side='left')
        ttk.Button(actions,text='전체 입력 중단',command=self.stop_inputs).pack(side='left',padx=4)
        self.reason=tk.StringVar(value='좌표 보정 후 자동 우클릭을 켜세요.')
        ttk.Label(actions,textvariable=self.reason,wraplength=700).pack(side='left',padx=6)
        tabs=ttk.Notebook(root); tabs.pack(fill='both',expand=True,padx=8)
        # --- 연결 탭: 캡처 어댑터, 블루투스, 노트북 영상 ---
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
        # HID 가 goto 뒤 클릭 전에 노트북 커서 위치를 확인할 때 영상 TCP 연결을 쓰므로, 'start' 명령 전에 연결해 둔다.
        self.bluetooth.cursor_check = self.feed.confirm_cursor
        self.screen_mode = tk.StringVar(value='자동')
        self.screen_detail = tk.StringVar()
        # shot 은 "한 장 요청" 누른 횟수. 값이 바뀌면 DecisionRuntime.advance_video 가 새 한 장 요청으로 본다.
        self.shot = 0
        # 노트북 JPEG 수신 스레드. 종료는 close 에서 feed.stop 이벤트로 알린다.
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
        # --- 보정·시퀀스·전투 탭 ---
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
        # 귓속말 확인·본캐 사망은 패킷으로 확정할 수 없어 사용자가 직접 켜고 끈다. 버튼이 state 속성을 바로 뒤집는다.
        # lambda 기본 인자 f=flag 로 반복 변수를 고정해 두 버튼이 마지막 flag 를 공유하지 않게 한다.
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
        # 객체 목록: iid 는 객체 ID 문자열이며 refresh 가 갱신·삭제의 키로 쓴다.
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
        """log 는 시각을 붙인 한 줄을 application.log 와 로그 창에 씁니다.
        로그 창은 600줄을 넘으면 앞 99줄을 지워 Text 위젯이 끝없이 커져 느려지지 않게 합니다.
        Tk 스레드 전용입니다(다른 스레드는 ('log', …) 이벤트를 씀).
        """
        line=f'{time.strftime("%H:%M:%S")} {text}\n'
        self.log_file.write(line)
        # 사용자가 편집하지 못하게 평소에는 disabled 로 두고, 쓸 때만 잠시 normal 로 바꾼다.
        self.logs.configure(state='normal'); self.logs.insert('end',line)
        if int(self.logs.index('end-1c').split('.')[0])>600: self.logs.delete('1.0','100.0')
        self.logs.see('end'); self.logs.configure(state='disabled')

    def guarded(self,action):
        """guarded 는 action 을 실행하고, 예외가 나면 로그와 오류 창으로 보여 준 뒤 None 을 돌려줍니다.
        버튼 콜백의 예외가 Tk 콜백 밖으로 새면 사용자에게 보이지 않으므로, 검증 실패(ValueError 등)를 메시지로 드러냅니다.
        """
        try: return action()
        except Exception as error: self.log(str(error)); messagebox.showerror('오류',str(error)); return None

    def start_capture(self):
        """start_capture 는 선택한 어댑터로 캡처를 시작하고 판단 런타임의 캐릭터 상태를 새로 만듭니다.
        이미 접속한 게임은 TCP 시작(SYN)을 놓쳐 해석되지 않으므로 재접속을 안내합니다.
        """
        def action():
            """action 은 guarded 로 감싸 실행할 캡처 시작 본문입니다.
            어댑터 문자열 "번호. 이름" 에서 tshark 가 받는 번호만 떼어 넘깁니다.
            """
            if not self.adapter.get(): raise ValueError('어댑터를 선택하세요.')
            self.capture.start(self.adapter.get().split('.',1)[0],self.server.get().strip())
            self.decision.start_capture()
            self.log('실시간 캡처 시작. 이미 접속 중이면 재접속하여 TCP 시작과 캐릭터 상태를 수집하세요.')
        self.guarded(action)

    def stop_capture(self):
        """stop_capture 는 진행 중 보정 기록을 취소하고 입력을 멈춘 뒤 캡처를 중지합니다.
        캡처가 멈추면 상태가 더 갱신되지 않아 이후 자동 입력은 낡은 좌표를 쓰게 되므로 입력부터 멈춥니다.
        capturing 을 바로 False 로 둬 남은 'record' 이벤트를 poll 이 버리게 합니다.
        """
        self.cancel_corner()
        self.stop_inputs(); self.decision.state.capturing=False; self.capture.stop()

    def save_current_packets(self):
        """save_current_packets 는 최근 원본 TCP 패킷(최대 50개)을 pi/logs/packet_snapshots 에 저장하고 경로를 로그로 남깁니다.
        현장에서 해석이 이상할 때 그 순간의 원본을 바로 남겨 오프라인으로 분석하려는 기능입니다.
        """
        path, count = self.capture.save_recent_packets(self.log_dir/'packet_snapshots')
        self.log(f'최근 패킷 {count}개 저장 · {path}')

    def stop_inputs(self):
        """stop_inputs 는 자동 사냥을 끄고 진행 중 HID 시퀀스를 취소한 뒤 토글 버튼을 되돌립니다.
        "전체 입력 중단" 버튼과 캡처 종료·연결 종료·창 닫기가 모두 이 한 경로로 입력을 멈춥니다.
        """
        self.decision.stop_inputs()
        self.toggle.configure(text='자동 우클릭 켜기'); self.reason.set('입력 중단')

    def disconnect(self):
        """disconnect 는 입력을 멈추고 BLE 상태를 비운 뒤 HID 프로세스 중지를 요청합니다.
        상태를 즉시 비워 중지가 끝나기 전에 Hunter 가 연결된 것으로 보고 새 입력을 내지 않게 합니다.
        """
        self.stop_inputs(); self.decision.ble_status={}; self.bluetooth.commands.put('stop')

    def toggle_hunt(self):
        """toggle_hunt 는 자동 우클릭을 켜거나 끕니다.
        켤 때 DecisionRuntime.start_hunting 이 캡처·BLE·보정 조건을 검사하고, 실패하면 guarded 가 사유를 보여 줍니다.
        """
        if self.decision.hunter.enabled:
            self.stop_inputs(); return
        def action():
            """action 은 최소 포만감 입력값을 정수로 읽어 자동 우클릭을 켭니다.
            숫자가 아니면 int 가 ValueError 를 내고 guarded 가 오류 창으로 보여 줍니다.
            """
            self.decision.start_hunting(int(self.satiety.get()))
            self.toggle.configure(text='자동 우클릭 끄기'); self.log('자동 우클릭 켜짐 · 전투 종료 후에도 유지')
        self.guarded(action)

    def test_mouse(self):
        """test_mouse 는 노트북 커서를 화면 중앙 (960,540) 으로만 옮깁니다(클릭 없음).
        게임 캡처·보정 없이 BLE 절대 좌표 마우스 연결을 확인하려는 기능입니다.
        """
        def action():
            """action 은 goto 한 단계짜리 시퀀스를 제출합니다.
            run_sequence 가 BLE·자동 입력 상태를 검사해 실패하면 guarded 가 보여 줍니다.
            """
            self.run_sequence([{'goto':{'x':960,'y':540}}])
            self.log('마우스 테스트 전송: 노트북 포인터가 (960,540)으로 이동했는지 확인하세요. 클릭은 보내지 않습니다.')
        self.guarded(action)

    def settings(self):
        """settings 는 입력한 우클릭 Y 보정값과 게임 영역을 검증해 (offset, viewport) 로 돌려줍니다.
        NaN·무한대가 저장되면 이후 모든 클릭 좌표 계산이 깨지므로 저장 전에 거부합니다.
        viewport 는 지금은 고정값 [240,0,1680,1080] 이라 범위 검사는 항상 통과합니다(입력란이 있던 시절의 흔적으로 보임).
        """
        import math
        offset=float(self.offset.get()); viewport=[240,0,1680,1080]
        if not math.isfinite(offset): raise ValueError('Y 보정은 유한한 숫자여야 합니다.')
        if len(viewport)!=4 or not (0<=viewport[0]<viewport[2]<=1920 and 0<=viewport[1]<viewport[3]<=1080): raise ValueError('게임 영역 범위를 확인하세요.')
        return offset,viewport

    def start_corner(self):
        """start_corner 는 좌상단 이동 기록 한 건을 시작합니다.
        시작 전에 자동 입력을 멈춰(DecisionRuntime.start_corner) 사용자의 수동 우클릭 외 이동이 섞이지 않게 합니다.
        """
        def action():
            """action 은 기록을 시작하고 안내 문구를 화면에 보여 줍니다.
            캡처·내 좌표가 없으면 DecisionRuntime 이 ValueError 를 냅니다.
            """
            self.decision.start_corner()
            self.corner_info.set(self.decision.corner.message)
            self.log('1회 기록 시작 · 게임 좌상단 (240,0)을 우클릭하고 실제 도착 후 이동 종료를 누르세요.')
        self.guarded(action)

    def finish_corner(self):
        """finish_corner 는 진행 중 기록을 현재 내 좌표로 끝내 저장하고 기록 표를 갱신합니다.
        도착 판정은 사람이 화면을 보고 하므로 이 버튼이 기록 한 건의 끝입니다.
        """
        def action():
            """action 은 기록을 완료·저장하고 방금 저장한 기록을 로그로 남깁니다.
            새 좌표가 없거나 출발과 같으면 CornerCalibration.finish 가 ValueError 를 냅니다.
            """
            self.decision.finish_corner()
            self.refresh_corner_records()
            self.corner_info.set(self.decision.corner.message)
            item=self.decision.corner.records[-1]
            self.log(f'이동 종료 · 내 ID {self.decision.state.world.player} · {item["start"]} → {item["end"]} 저장 ({len(self.decision.corner.records)}개)')
        self.guarded(action)

    def cancel_corner(self):
        """cancel_corner 는 진행 중 기록만 취소하고 완료된 기록은 남깁니다.
        캡처 중지·연결 종료 때도 불려, 끊긴 사이의 이동이 기록에 섞이지 않게 합니다.
        """
        self.decision.corner.cancel()
        self.corner_info.set(self.decision.corner.message)

    def refresh_corner_records(self):
        """refresh_corner_records 는 완료된 이동 기록 표를 다시 그립니다.
        iid 를 목록 인덱스로 둬 delete_corner_record 가 선택 행을 바로 records 인덱스로 쓰게 합니다(그래서 삭제 후 매번 다시 그림).
        """
        self.record_table.delete(*self.record_table.get_children())
        for i,record in enumerate(self.decision.corner.records):
            a,b=record['start'],record['end']
            self.record_table.insert('','end',iid=str(i),values=(str(tuple(a)),str(tuple(b)),str((b[0]-a[0],b[1]-a[1]))))

    def delete_corner_record(self):
        """delete_corner_record 는 표에서 선택한 이동 기록 하나를 지우고 파일에 바로 저장합니다.
        벽·맵 경계에 막힌 회차를 빼야 apply 의 25% 편차 검사를 통과할 수 있어 회차 단위 삭제가 필요합니다.
        """
        selected=self.record_table.selection()
        if selected:
            self.decision.corner.records.pop(int(selected[0])); self.decision.corner.save(self.decision.records_path)
            self.refresh_corner_records(); self.corner_info.set(f'저장된 이동 기록 {len(self.decision.corner.records)}개')

    def clear_corner_records(self):
        """clear_corner_records 는 진행 중 기록을 취소하고 완료 기록을 모두 지워 저장합니다.
        화면 배율·줌이 바뀌면 이전 기록이 모두 무효라 처음부터 다시 모아야 합니다(README).
        """
        self.cancel_corner(); self.decision.corner.records.clear(); self.decision.corner.save(self.decision.records_path)
        self.refresh_corner_records(); self.corner_info.set('이동 기록 전체 삭제됨')

    def apply_corner(self):
        """apply_corner 는 모은 이동 기록으로 화면 매핑을 보정해 저장합니다.
        보정은 사용자가 명시적으로 누를 때만 적용해, 기록을 모으는 중의 불완전한 표본으로 클릭 좌표가 바뀌지 않게 합니다.
        """
        def action():
            """action 은 보정을 적용하고 결과를 안내합니다.
            기록이 3개 미만이거나 회차 편차가 크면 CornerCalibration.apply 가 ValueError 를 냅니다.
            """
            self.decision.apply_corner()
            self.corner_info.set(f'이동 기록 {len(self.decision.corner.records)}개로 보정 적용 · 이동 미리보기로 확인하세요.')
            self.log('좌상단 보정 적용 완료 (도착 위치 기반 추정값)')
        self.guarded(action)

    def save_click_offset(self):
        """save_click_offset 은 우클릭 출력 Y 보정값만 저장합니다(매핑 계수는 바꾸지 않음).
        오프셋은 클릭 출력 단계에서만 쓰이므로 보정 기록 없이도 저장할 수 있습니다.
        """
        def action():
            """action 은 입력값을 검증해 DecisionRuntime 에 넘기고 저장 결과를 로그로 남깁니다.
            숫자가 아니면 float 가 ValueError 를 냅니다.
            """
            offset,_=self.settings()
            self.decision.set_click_offset(offset)
            self.log(f'우클릭 출력 Y 보정 {offset:+g}픽셀 저장 · 매핑 계수는 변경하지 않음')
        self.guarded(action)

    def reset_mapping(self):
        """reset_mapping 은 보정을 지우고(mapping.json 삭제) Y 보정 입력란을 기본값 -80 으로 되돌립니다.
        완료된 이동 기록은 지우지 않아, 같은 기록으로 다시 보정할 수 있습니다.
        -80 은 ScreenMapping.y_offset 기본값과 같아야 합니다.
        """
        self.decision.reset_mapping()
        self.corner_info.set(self.decision.corner.message)
        self.offset.set('-80')

    def preview(self):
        """preview 는 객체 목록에서 선택한 객체의 예상 화면 좌표로 커서만 옮깁니다(클릭 없음).
        자동 우클릭을 켜기 전에 보정이 맞는지 눈으로 확인하려는 기능이며, Y 보정은 더하지 않은 좌표를 씁니다.
        """
        def action():
            """action 은 선택 행의 iid(객체 ID 문자열)로 미리보기를 요청합니다.
            선택이 없거나 좌표가 없으면 ValueError 로 안내합니다.
            """
            selection = self.entities.selection()
            if not selection:
                raise ValueError('객체를 먼저 선택하세요.')
            self.decision.preview_target(int(selection[0]))
        self.guarded(action)

    def run_sequence(self, sequence):
        """run_sequence 는 시퀀스 탭·마우스 테스트의 수동 시퀀스를 DecisionRuntime 에 제출합니다.
        자동 입력·보정과 동시에 실행되지 않게 하는 검사는 DecisionRuntime.run_sequence 한 곳에 둡니다.
        """
        self.decision.run_sequence(sequence)

    def request_shot(self):
        """request_shot 은 노트북 화면 한 장을 요청합니다.
        shot 카운터를 올려 같은 "사진 한 장" 모드에서도 새 요청으로 구분되게 합니다(advance_video 가 비교).
        """
        self.shot += 1
        self.screen_mode.set('사진 한 장')

    def show_frame(self):
        """show_frame 은 마지막으로 받은 노트북 JPEG 를 960×540 이하로 줄여 새 창에 보여 줍니다.
        PIL 은 이 기능에서만 쓰므로 필요할 때 불러옵니다.
        """
        from PIL import Image, ImageTk
        _, latest = self.decision.frames.snapshot()
        # latest[1] 은 JPEG 바이트.
        if not latest or not latest[1]:
            raise ValueError('수신 화면을 기다려 주세요.')
        frame = Image.open(BytesIO(latest[1]))
        frame.thumbnail((960,540))
        popup = tk.Toplevel(self.root)
        popup.title('수신 화면')
        photo = ImageTk.PhotoImage(frame)
        label = ttk.Label(popup, image=photo)
        # PhotoImage 는 파이썬 참조가 사라지면 Tk 에서도 지워져 빈 창이 되므로 위젯에 참조를 붙여 둔다.
        label.image = photo
        label.pack()

    def refresh(self):
        """refresh 는 영상 요청 모드를 진행시키고 상단 상태·BLE·보정·객체 목록 표시를 갱신합니다.
        영상 요청(advance_video)도 여기서 부르므로, 전투 판독·전투 입력도 이 주기에 진행됩니다.
        객체 목록은 iid 로 기존 행을 갱신하고 사라진 객체만 지워 선택이 매번 풀리지 않게 합니다.
        """
        w=self.decision.state.world; own=w.entities.get(w.player)
        stage, reason, connection, rate = self.decision.advance_video(self.screen_mode.get(), self.shot)
        self.battle_detail.set(self.decision.battle_detail)
        # rate: 요청 FPS. 1 이면 한 장, 0 이면 요청 안 함.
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
        """poll 은 이벤트 큐를 비워 처리하고 자동 입력 판단·화면 갱신을 한 뒤 자신을 다시 예약합니다.
        앱의 판단 주기 자체이며, 한 번에 최대 1000개만 처리해 패킷 폭주 때도 화면이 멈추지 않게 합니다.
        다음 주기: 전투 중 12ms, 자동 사냥 중 25ms, 그 외 100ms(전투 판독과 우클릭 반응을 빠르게, 평소엔 CPU 를 아낌).
        'record'·'capture_end'·'connection_end' 는 현재 캡처 generation 일 때만 반영해 이전 캡처의 늦은 이벤트를 버립니다.
        """
        for _ in range(1000):
            try: kind,value=self.events.get_nowait()
            except queue.Empty: break
            if kind=='log': self.log(value)
            elif kind=='adapters':
                self.adapters['values']=value
                # 선택이 없거나 목록에 없으면 노트북 연결용 eth0 을 우선 고른다.
                if value and self.adapter.get() not in value:
                    self.adapter.set(next((v for v in value if 'eth0' in v),value[0]))
            elif kind=='record':
                generation,record=value
                if generation==self.capture.generation and self.decision.state.capturing:
                    self.decision.apply_record(record)
            elif kind=='ble': self.decision.ble_status=value
            elif kind=='capture_end' and value==self.capture.generation:
                # 해석 스레드가 끝났으므로 여기서 control 을 비워야 새 캡처를 시작할 수 있다.
                self.capture.control=None; self.cancel_corner(); self.stop_inputs(); self.decision.state.capturing=False; self.log('캡처 종료')
            elif kind=='connection_end':
                generation,peer=value
                # 지금 추적 중인 게임 연결이 닫힌 경우만 입력을 멈춘다(다른 TCP 연결의 FIN/RST 는 무시).
                if generation==self.capture.generation and peer==self.decision.state.peer:
                    self.decision.state.connection_closed=True; self.stop_inputs(); self.cancel_corner(); self.log('게임 TCP 연결 종료')
            elif kind=='ble_closed' and self.closing:
                # HID 가 키·버튼을 해제하고 끝났으므로 창을 닫는다. 재예약하지 않고 끝낸다.
                self.finish_close(); return
        # advance 안에서 기록이 끝날(취소될) 수 있어, 진행 중이던 경우 바뀐 안내 문구를 반영한다.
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
        """close 는 창 닫기 요청에서 캡처·입력·영상 수신을 멈추고 HID 종료를 요청합니다.
        HID 가 눌린 키·버튼을 해제하기 전에 창을 없애면 노트북에 키가 눌린 채 남을 수 있어 'ble_closed' 를 기다린 뒤 닫습니다.
        HID 가 응답하지 않아도 30초 뒤에는 강제로 finish_close 합니다. 두 번 눌러도 한 번만 처리합니다.
        """
        if self.closing: return
        self.closing = self.decision.closing = True; self.stop_capture(); self.bluetooth.commands.put('quit')
        self.feed.stop.set()
        self.log('입력 해제 및 Bluetooth 종료 중…'); self.root.after(30000,self.finish_close)

    def finish_close(self):
        """finish_close 는 진단 로그를 닫고 stdout/stderr 를 되돌린 뒤 창을 없앱니다.
        stdout 을 되돌린 뒤에 로그 파일을 닫아, 닫힌 뒤 들어오는 print 가 LogTee 로 가지 않게 합니다.
        'ble_closed' 경로와 30초 타이머 경로 중 먼저 온 쪽이 부르며, root.destroy 뒤에는 남은 after 콜백이 실행되지 않는 것으로 보입니다.
        """
        self.decision.close_logs()
        sys.stdout=self.original_stdout; sys.stderr=self.original_stderr
        self.log_file.close(); self.root.destroy()
