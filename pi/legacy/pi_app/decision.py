"""Tk 위젯과 분리된 앱 판단·상태의 중심(DecisionRuntime)입니다.

계층: 해석·판단. 패킷 해석 결과(apply_record)와 영상 판독 결과(advance_video)를 받아
캐릭터 상태·일반 필드 자동 우클릭(Hunter)·전투 진행(BattleCamera)을 판단하고, HID 서비스에 시퀀스를 제출한다.
호출자: pi_app/ui.py 의 Application 이 Tk 이벤트 루프(poll·refresh, 12~100ms 주기)에서 부른다.
그래서 이 모듈의 공개 메서드는 Tk 스레드에서만 불린다고 가정하며 락을 두지 않는다.
예외: archive_received_frame 은 영상 수신 스레드, save_rejection_reason 은 영상 해석 스레드,
입력 결과 콜백(record_result)은 HID 결과 스레드에서 불린다.
부르는 것: CharacterState(state.py), Hunter(hunting.py), BattleCamera(battle_camera.py),
FrameInterpretation(frame_input.py), BattleTrace(battle_trace.py), ScreenMapping·CornerCalibration, HID 서비스.
"""
import json
import subprocess
import time
from math import dist

from hid_sequence import validate_sequence
from .battle_camera import BATTLE_FPS, BattleCamera
from .battle_inputs import BattleInputs
from .battle_trace import BattleTrace
from .corner_calibration import CornerCalibration
from .frame_analysis import RETREAT_DIALOG, RETREAT_MENU, RETREAT_NO_OVERLAY
from .frame_input import FrameInterpretation
from .hunting import Hunter, monster_type
from .mapping import ScreenMapping
from .state import CharacterState
from .targeting import exclusion_reason
from .world import is_monster, is_typed_monster

# 전투 불가 신호(C2S 0x30DE) 뒤 노트북 영상을 저장하는 요청 속도(FPS)와 기간(초)입니다.
# 노트북 송신 기록(video_tx)과 Pi 수신 기록(video_rx)을 같은 구간으로 대조하려고 고정값으로 둡니다(PI_APP_README).
REJECTION_RECORD_FPS = 20
REJECTION_RECORD_SECONDS = 20


class DecisionRuntime:
    """DecisionRuntime 은 패킷·영상·HID 결과를 모아 다음 입력을 정하는 판단 런타임입니다.
    Tk 위젯과 분리해 두어 UI 없이도 판단 흐름을 테스트하고, HID 제출 경로를 이 객체(와 하위 상태 머신) 하나로 모으려고 존재합니다.
    상태 대부분은 Tk 스레드에서만 바뀐다고 가정합니다(락 없음).
    """

    def __init__(self, config, log_dir, events, bluetooth, log):
        """__init__ 은 설정 파일을 읽고 상태·보정·진단 기록기·영상 해석기를 만듭니다.
        설정 파일이 깨져 있어도 앱이 뜨도록 읽기 실패는 로그만 남기고 기본값으로 진행합니다.
        config: 설정 디렉터리(Path, ~/.config/pi-packet), log_dir: pi/logs, events: UI 이벤트 큐,
        bluetooth: BLE 서비스(.hid 로 시퀀스 제출), log: UI 로그 함수.
        """
        self.config, self.log_dir, self.events, self.bluetooth, self.log = config, log_dir, events, bluetooth, log
        self.state = CharacterState()
        self.mapping = ScreenMapping()
        self.hunter = Hunter()
        self.corner = CornerCalibration()
        self.ble_status = {}
        self.manual_future = None
        self.closing = False
        self.single_request = None
        self.battle_detail = ''
        self.battle_inputs = BattleInputs(self.config/'battle_inputs.json')
        try:
            self.battle_inputs.load()
        except (OSError, ValueError, KeyError, TypeError) as error:
            self.events.put(('log', f'전투 입력 설정 읽기 실패 · 기본값 사용 · {error}'))
        self.map_path=self.config/'mapping.json'
        self.records_path=self.config/'corner_records.json'
        if self.map_path.exists():
            try: self.mapping=ScreenMapping.load(self.map_path)
            except Exception as error: self.events.put(('log',f'좌표 설정 읽기 실패: {error}'))
        # 레터박스 게임 영역 (240,0)~(1680,1080) 이 아닌 옛 전체 화면 보정은 좌표가 어긋나므로 버린다.
        # 사용자가 정한 우클릭 Y 보정값만 이어받는다.
        if self.mapping.viewport != [240,0,1680,1080]:
            self.mapping=ScreenMapping(y_offset=self.mapping.y_offset)
            self.events.put(('log','기존 보정을 해제했습니다. 레터박스 영역 (240,0)~(1680,1080) 기준으로 다시 보정하세요.'))
        if self.records_path.exists():
            try: self.corner.load(self.records_path)
            except Exception as error: self.events.put(('log',f'이동 기록 읽기 실패: {error}'))
        self.battle_camera = None
        self.trace = BattleTrace(self.log_dir/'battle_diagnostics', self.events)
        self.video_trace = BattleTrace(self.log_dir/'video_rx', self.events, manifest='frames.jsonl')
        # 전투 불가 영상 기록: recording 은 기록 ID(time_ns), record_until 은 끝나는 monotonic 시각.
        self.rejection_recording = None
        self.rejection_record_until = 0
        # 전투 거절 14 를 받으면 True. 사용자가 자동 우클릭을 다시 켤 때까지 모든 입력 제출을 막는다.
        self.rejection_paused = False
        # 전투 진단(trace.jsonl) 상태: 현재 전투 키·디렉터리, 마지막으로 기록한 프레임·판단, 입력 번호.
        self.trace_key = None
        self.trace_dir = None
        self.trace_frame = None
        self.trace_decision = None
        self.trace_input = 0
        # 입력이 끝난 시각과 입력 번호. 그 뒤에 요청한 첫 프레임에 after_input 으로 이어 붙인다.
        self.trace_post_at = None
        # 1초 단위 프레임 수신률 집계용 (첫 요청 시각, 첫 frame_id, 받은 수, 판독 성공 수).
        self.trace_rate = None
        self.battle_wait = None
        self.battle_wait_since = 0
        # 사용자가 입력을 멈춘 전투의 키. 같은 전투에서는 자동 전투 입력을 다시 시작하지 않는다.
        self.battle_handled = None
        self.frames = FrameInterpretation(self.archive_received_frame, self.save_rejection_reason)

    def start_capture(self):
        """start_capture 는 새 캡처를 위해 캐릭터 상태를 새로 만들고 캡처 중으로 표시합니다.
        이전 캡처의 세션·엔티티·전투 번호가 새 연결 판단에 섞이지 않게 하려고 상태를 통째로 교체합니다.
        """
        self.state = CharacterState()
        self.state.capturing = True
        self.rejection_recording = None

    def start_hunting(self, min_satiety):
        """start_hunting 은 전제 조건을 검사한 뒤 일반 필드 자동 우클릭을 켭니다.
        보정·BLE 마우스·캡처 없이 켜지면 엉뚱한 좌표를 누르게 되므로, 하나라도 빠지면 ValueError 로 거부합니다.
        전투 거절 14 로 멈춘 상태도 여기서만 풀린다(사용자가 게임에서 확인했다는 뜻).
        """
        if self.closing or not self.state.capturing:
            raise ValueError('캡처를 먼저 시작하세요.')
        if self.corner.active:
            raise ValueError('좌상단 보정을 완료하거나 취소하세요.')
        if not self.ble_status.get('absolute_mouse'):
            raise ValueError('노트북에서 BLE 절대 마우스 연결을 완료하세요.')
        if self.mapping.x_coeff is None:
            raise ValueError('좌표 보정을 먼저 완료하세요.')
        if self.manual_future and not self.manual_future.done():
            raise ValueError('시퀀스 실행 중입니다.')
        if min_satiety < 0:
            raise ValueError('포만감은 0 이상입니다.')
        if self.rejection_paused:
            self.rejection_paused = False
            self.state.rejected = False
        self.hunter.min_satiety = min_satiety
        self.hunter.enabled = True

    def stop_inputs(self):
        """stop_inputs 는 자동 우클릭을 끄고 진행 중인 HID 입력을 중단합니다.
        전투 중에 불리면 그 전투를 처리 완료(battle_handled)로 표시해, 사용자가 멈춘 전투에 자동 전투 입력이 다시 붙지 않게 합니다.
        """
        if self.state.world.battle:
            self.battle_handled = (self.state, self.state.world.session, self.state.battle_number)
            if self.trace_dir is not None:
                self.trace.record(self.trace_dir, 'stop_inputs', battle_number=self.state.battle_number)
        self.hunter.stop(self.bluetooth.hid)

    def start_corner(self):
        """start_corner 는 좌상단 이동 기록 한 회를 시작합니다.
        출발 좌표가 내 캐릭터의 게임 좌표여야 하므로 좌표를 받기 전에는 시작하지 않고, 기록 중 자동 입력이 캐릭터를 움직이지 않게 입력을 먼저 멈춥니다.
        """
        if not self.state.capturing:
            raise ValueError('실시간 캡처를 먼저 시작하세요.')
        if self.manual_future and not self.manual_future.done():
            raise ValueError('시퀀스를 먼저 중단하세요.')
        own = self.state.world.entities.get(self.state.world.player)
        if not own or own.x is None:
            raise ValueError('캐릭터 좌표를 먼저 수신하세요.')
        self.stop_inputs()
        self.corner.begin(self.state.world, time.time())

    def finish_corner(self):
        """finish_corner 는 진행 중인 이동 기록을 끝내고 기록 목록을 파일에 저장합니다.
        재실행 후에도 모은 기록을 다시 쓰려고 회차마다 바로 저장합니다(corner_records.json).
        """
        if not self.state.capturing:
            raise ValueError('캡처가 중지되어 있습니다.')
        self.corner.finish(self.state.world, time.time())
        self.corner.save(self.records_path)

    def apply_corner(self):
        """apply_corner 는 모은 이동 기록으로 화면 매핑을 계산해 적용·저장합니다.
        매핑이 바뀌는 동안 이전 매핑으로 만든 입력이 나가지 않게 입력을 먼저 멈춥니다.
        """
        self.stop_inputs()
        self.corner.apply(self.mapping)
        self.mapping.save(self.map_path)

    def set_click_offset(self, offset):
        """set_click_offset 은 자동 우클릭 출력에만 더하는 Y 보정(px)을 바꾸고 저장합니다.
        매핑 계수는 다시 계산하지 않으며, 진행 중인 입력이 옛 보정값으로 끝나지 않게 먼저 멈춥니다.
        """
        self.stop_inputs()
        self.mapping.y_offset = offset
        self.mapping.save(self.map_path)

    def reset_mapping(self):
        """reset_mapping 은 진행 중인 기록과 입력을 취소하고 화면 매핑을 초기화·삭제합니다.
        보정 없이 자동 우클릭이 켜지지 않도록 저장 파일까지 지웁니다(y_offset 도 기본값으로 돌아간다).
        """
        self.corner.cancel()
        self.stop_inputs()
        self.mapping = ScreenMapping()
        self.map_path.unlink(missing_ok=True)

    def preview_target(self, ident):
        """preview_target 은 선택한 객체의 예상 화면 좌표로 마우스만 옮깁니다(클릭 없음).
        보정이 맞는지 사용자가 눈으로 확인하는 수단이라, 우클릭 Y 보정을 더하지 않은 매핑 좌표를 씁니다.
        ident: 16비트 객체 ID. 좌표가 없으면 ValueError.
        """
        world = self.state.world
        own, entity = world.entities.get(world.player), world.entities.get(ident)
        if not own or own.x is None or own.y is None:
            raise ValueError(f'내 객체 ID {world.player}의 좌표가 없습니다.')
        if not entity or entity.x is None or entity.y is None:
            raise ValueError('선택 객체가 제거되었거나 현재 좌표가 없습니다.')
        x, y = self.mapping.project(own.x, own.y, entity.x, entity.y)
        self.run_sequence([{'goto': {'x': x, 'y': y}}])
        self.log(f'객체 {ident:04X} 이동 → ({x},{y}) · 좌표 수신 {max(0,time.time()-entity.seen):.1f}초 전')

    def run_sequence(self,sequence, *, battle=False):
        """run_sequence 는 시퀀스를 검증해 HID 서비스에 제출하고 future 를 manual_future 에 둡니다.
        HID 실행기는 한 번에 한 시퀀스만 받으므로, 자동 우클릭·다른 시퀀스·보정·거절 14 정지와 겹치면 ValueError 로 거부합니다.
        battle=True 는 전투 상태 머신이 부르는 경우로, 자동 우클릭이 켜져 있어도 허용하고 지터(jitter)를 끕니다.
        좌표는 1920×1080 노트북 화면 픽셀입니다.
        """
        if self.closing: raise ValueError('종료 중입니다.')
        if self.rejection_paused: raise ValueError('게임에서 직접 확인한 뒤 자동 우클릭을 다시 켜세요.')
        if self.corner and self.corner.active: raise ValueError('좌상단 보정을 완료하거나 취소하세요.')
        if self.hunter.enabled and not battle: raise ValueError('자동 우클릭을 먼저 끄세요.')
        if self.hunter.future is not None and not self.hunter.future.done(): raise ValueError('자동 입력 중단 완료를 기다리세요.')
        if self.manual_future and not self.manual_future.done(): raise ValueError('다른 시퀀스 실행 중입니다.')
        if not self.ble_status.get('running'): raise ValueError('블루투스 연결을 먼저 시작하세요.')
        steps=validate_sequence(sequence,1920,1080)
        # 마우스/키보드 보고서 중 실제로 쓰는 쪽의 BLE 구독만 요구한다.
        needs_mouse=any(s.name in ('goto','click','mousedown','mouseup') for s in steps)
        needs_keys=any(s.name in ('keyboard','keyboard_string','keydown','keyup') for s in steps)
        if needs_mouse and not self.ble_status.get('absolute_mouse'): raise ValueError('BLE 마우스 연결 대기 중입니다.')
        if needs_keys and not self.ble_status.get('keyboard'): raise ValueError('BLE 키보드 연결 대기 중입니다.')
        # 전투 중에는 시퀀스 지연이 고정값이어야 하므로(DEVELOPMENT.md) 지터를 끈다.
        self.manual_future=self.bluetooth.hid.submit_sequence(sequence, jitter=not (battle or self.state.world.battle))
        self.log('시퀀스 실행 시작')

    def archive_received_frame(self, recording, jpg, timing):
        """archive_received_frame 은 전투 불가 기록 구간에 받은 JPEG 를 video_rx/rejection_<ID>/ 에 저장 요청합니다.
        노트북 쪽 송신 기록과 시퀀스·송신 시각(sender_ns)으로 1:1 대조하려고 파일명에 둘을 넣습니다.
        영상 수신 스레드에서 불리며, 실제 쓰기는 BattleTrace 작업 스레드가 합니다(대기열이 차면 버린다).
        """
        name = f'{timing["sequence"]:08d}_{timing["sender_ns"]}.jpg'
        directory = self.video_trace.directory / f'rejection_{recording}'
        self.video_trace.record(directory, 'received', image=jpg, image_name=name, **timing)

    def save_rejection_reason(self, jpg):
        """save_rejection_reason 은 전투 거절 14 때 받은 전체 화면을 logs/14/reason.png 로 덮어쓰고 외부 후처리를 실행합니다.
        외부 OCR 후처리(stprocess.py)가 항상 같은 경로의 마지막 사진을 읽으므로, 임시 파일에 쓴 뒤 replace 로 원자적으로 바꿉니다.
        영상 해석 스레드에서 불리며 후처리 종료를 기다리는 동안(타임아웃 없음) 그 스레드의 영상 판독이 멈춥니다.
        """
        path = self.log_dir / '14' / 'reason.png'
        temporary = path.with_suffix('.tmp')
        try:
            # OpenCV 는 필요할 때만 불러 영상 기능 없는 환경에서도 모듈 import 가 되게 한 것으로 보인다.
            import cv2
            import numpy as np

            frame = cv2.imdecode(np.frombuffer(jpg, dtype=np.uint8), cv2.IMREAD_COLOR)
            if frame is None:
                raise ValueError('JPEG 해석 실패')
            ok, png = cv2.imencode('.png', frame)
            if not ok:
                raise ValueError('PNG 저장 형식 변환 실패')
            path.parent.mkdir(parents=True, exist_ok=True)
            temporary.write_bytes(png.tobytes())
            temporary.replace(path)
            self.events.put(('log', f'전투 거절 14 사진 저장 · {path}'))
        except Exception as error:
            # 사진 저장에 실패하면 이전 사진으로 후처리하지 않도록 여기서 끝낸다.
            self.events.put(('log', f'전투 거절 14 사진 저장 실패 · {error}'))
            return
        try:
            # Pi 의 고정 경로에 설치된 별도 가상환경 도구다. 경로는 PI_APP_README 와 같다.
            subprocess.run([
                '/home/pi/stprocess/.venv/bin/python',
                '/home/pi/ocr_app/stprocess.py',
            ], check=True)
            self.events.put(('log', '전투 거절 14 사진 후처리 완료'))
        except subprocess.CalledProcessError as error:
            self.events.put(('log', f'전투 거절 14 사진 후처리 실패 · 종료 코드 {error.returncode}'))
        except OSError as error:
            self.events.put(('log', f'전투 거절 14 사진 후처리 시작 실패 · {error}'))

    def trace_battle_frame(self, battle_key, stage, latest, connection):
        """trace_battle_frame 은 전투 단계의 판독 프레임 하나를 전투 진단(trace.jsonl)에 기록합니다.
        입력 누락·지연을 나중에 프레임 단위로 대조하려고 네트워크·분석·UI 지연과 1초 단위 수신률을 함께 남깁니다.
        battle_key: (CharacterState, session, battle_number). latest: FrameInterpretation 의 판독 튜플
        (key, jpeg, pattern, detail, camera, requested_at, timing, scene). 시각은 모두 time.monotonic 기준입니다.
        """
        # 전투 단계를 벗어나면 진단 파일을 닫는다(end 기록).
        if stage not in ('전투 패턴 읽기', '전투'):
            if self.trace_dir is not None:
                self.trace.record(self.trace_dir, 'end', stage=stage, dropped=self.trace.dropped)
                self.trace_dir = None
            return
        # 새 전투이면 이전 진단을 닫고 전투 번호로 새 디렉터리를 연다.
        if self.trace_dir is None or self.trace_key != battle_key:
            if self.trace_dir is not None:
                self.trace.record(self.trace_dir, 'end', stage='새 전투', dropped=self.trace.dropped)
            self.trace_key = battle_key
            self.trace_dir = self.trace.new_battle(battle_key[2])
            self.trace_frame = self.trace_decision = self.trace_post_at = None
            self.trace_input = 0
            self.trace_rate = None
            self.trace.record(self.trace_dir, 'start', fps=BATTLE_FPS, connection=connection,
                              camera_control='nearest_enemy_lead_aim', input_settings=self.battle_inputs.data)
            self.log(f'전투 진단 저장 위치 · {self.trace_dir}')
        # 다른 전투의 프레임이거나 이미 기록한 프레임(같은 요청 시각)은 건너뛴다. latest[0] 의 앞 3개가 battle_key 다.
        if latest is None or latest[0][:3] != battle_key or latest[5] == self.trace_frame:
            return
        _, _, pattern, detail, camera, stamp, timing, scene = latest
        self.trace_frame = stamp
        now = time.monotonic()
        if self.trace_rate is None:
            self.trace_rate = (stamp, timing['frame_id'], 0, 0)
        first, first_id, count, valid = self.trace_rate
        count += 1
        valid += camera is not None
        # 1초 이상 모이면 요청률(frame_id 증가)·UI 반영률·건너뛴 프레임 수를 남기고 창을 다시 시작한다.
        if stamp - first >= 1:
            interval = stamp - first
            missing = timing['frame_id'] - first_id + 1 - count
            self.trace.record(self.trace_dir, 'frame_rate', expected_fps=BATTLE_FPS,
                              request_hz=round((timing['frame_id'] - first_id) / interval, 2),
                              ui_fps=round((count - 1) / interval, 2), camera_frames=valid, skipped=missing,
                              from_frame=first_id, to_frame=timing['frame_id'], sample_seconds=round(interval, 3))
            first, first_id, count, valid = stamp, timing['frame_id'], 1, int(camera is not None)
        self.trace_rate = (first, first_id, count, valid)
        # 입력 완료 뒤에 요청한 첫 프레임에만 그 입력 번호를 붙여, 입력 결과가 화면에 반영됐는지 볼 수 있게 한다.
        after_input = self.trace_post_at is not None and stamp > self.trace_post_at[0]
        preceding_input = self.trace_post_at[1] if after_input else None
        if after_input:
            self.trace_post_at = None
        self.trace.record(self.trace_dir, 'frame',
                          stage=stage, detail=detail, pattern=pattern,
                          center=camera[0] if camera else None,
                          points=camera[1] if camera else None, requested_at=stamp,
                          health_bars=len(scene.bars) if scene is not None else None,
                          center_overlay=scene.center_overlay if scene is not None else None,
                          network_ms=round((timing['received_at'] - stamp)*1000, 1),
                          analyze_ms=round((timing['ready_at'] - timing['received_at'])*1000, 1),
                          ui_delay_ms=round((now - timing['ready_at'])*1000, 1),
                          after_input=preceding_input, **timing)

    def trace_battle_decision(self, plan, code, latest, sequence=None):
        """trace_battle_decision 은 전투 판단 하나(입력·대기·와치독·오류 등)를 진단에 기록합니다.
        같은 판단이 매 poll 마다 되풀이 기록되면 로그가 넘치므로, 입력이 아닌 판단은 (code, 프레임, detail) 이 바뀔 때만 남깁니다.
        code: 'input'·'wait'·'busy'·'ble_wait'·'watchdog'·'error'·'retreat_unconfirmed'. 좌표는 1920×1080 노트북 픽셀입니다.
        """
        directory = self.trace_dir
        if directory is None:
            return
        stamp = latest[5] if latest else None
        decision = (code, stamp, plan.detail)
        if not sequence and decision == self.trace_decision:
            return
        self.trace_decision = decision
        center = latest[4][0] if latest and latest[4] else None
        delta = [target - origin for target, origin in zip(plan.target, center)] if plan.target and center else None
        self.trace.record(directory, code,
                          detail=plan.detail, frame_requested_at=stamp,
                          frame_id=latest[6]['frame_id'] if latest else None,
                          sequence_number=latest[6]['sequence'] if latest else None,
                          sender_ns=latest[6]['sender_ns'] if latest else None,
                          decision_wall_ns=time.time_ns(),
                          frame_status=latest[3] if latest else None, feed_status=self.battle_feed_status,
                          watchdog_reason=plan.timeout_reason,
                          retreat_stage=plan.retreat_stage, retreat_attempt=plan.retreat_attempts,
                          frame_age_ms=round((time.monotonic()-stamp)*1000, 1) if stamp is not None else None,
                          group_index=plan.index, target=plan.target, approach=plan.approach,
                          candidate_groups={direction: group.copy() for direction, group in plan.candidate_groups.items()},
                          idle_seconds=round(time.monotonic()-plan.last_progress, 3),
                          battle_seconds_left=round(max(0, plan.battle_deadline - time.monotonic()), 3),
                          center=center, delta=delta, aim=plan.last_aim, sequence=sequence,
                          input_id=self.trace_input if sequence else None)

    def update_battle_camera(self, battle_key, latest):
        """update_battle_camera 는 현재 전투의 BattleCamera 에 최신 관측을 주고, 나온 시퀀스를 HID 에 제출합니다.
        전투 입력은 한 번에 하나만 실행돼야 하므로 앞 입력·수동 시퀀스·자동 우클릭·보정이 진행 중이면 기다리고,
        와치독(퇴각 조건)이 걸리면 진행 중인 입력을 취소해 퇴각 시퀀스가 바로 나가게 합니다.
        Tk 스레드(advance_video)에서 불립니다. 시각은 time.monotonic 기준입니다.
        """
        plan = self.battle_camera
        if (plan is None or plan.key != battle_key or self.battle_handled == battle_key
                or self.closing or self.rejection_paused):
            return
        self.battle_detail = f'{self.state.pattern} · {plan.detail}'
        now = time.monotonic()
        # 퇴각 확인에 실패해 끝난 전투는 재시도 시각이 될 때까지 아무것도 하지 않는다.
        if plan.retreat_stage == 'failed' and plan.finished and not plan.retry_retreat_at_limit(now):
            return
        trigger = plan.retreat_trigger(now)
        if trigger and not plan.retreat_request_logged:
            plan.timeout_reason = trigger
            plan.retreat_request_logged = True
            self.trace_battle_decision(plan, 'watchdog', latest)
            self.log(plan.timeout_reason)
            # 실행 중인 어떤 입력이든 취소해야 다음 poll 에서 퇴각 시퀀스를 제출할 수 있다.
            pending = (plan.future, self.manual_future, self.hunter.future)
            if self.bluetooth.hid and any(f is not None and not f.done() for f in pending):
                self.bluetooth.hid.cancel_sequence()
        if plan.future is not None and not plan.future.done():
            # 본캐가 죽으면(UI 수동 전환) 공격 입력을 끊는다. 퇴각 단계의 입력은 끊지 않는다.
            if self.state.dead and not plan.finished and not plan.timeout_reason and self.bluetooth.hid:
                self.bluetooth.hid.cancel_sequence()
            return
        if (self.manual_future is not None and not self.manual_future.done()
                or self.hunter.future is not None and not self.hunter.future.done()
                or self.corner.active):
            self.trace_battle_decision(plan, 'busy', latest)
            return
        keys_ready = all(self.ble_status.get(k) for k in ('running', 'keyboard'))
        mouse_ready = all(self.ble_status.get(k) for k in ('running', 'absolute_mouse'))
        if not keys_ready and not plan.finished:
            self.battle_detail = f'{self.state.pattern} · 블루투스 키보드 연결 대기'
            self.trace_battle_decision(plan, 'ble_wait', latest)
            return
        # 사망 상태에서는 퇴각(끝났거나 와치독이 걸린 경우) 외의 전투 입력을 내지 않는다.
        if self.state.dead and not (plan.finished or plan.timeout_reason):
            return
        # 현재 전투의 프레임일 때만 관측으로 쓴다. observation = (요청 시각, 내 부대 중심, 점 목록).
        observation = retreat_view = scene = None
        if latest and latest[0][:3] == battle_key:
            if latest[4] is not None:
                observation = (latest[5], *latest[4])
            scene = latest[7]
            if latest[3] in (RETREAT_MENU, RETREAT_DIALOG, RETREAT_NO_OVERLAY):
                retreat_view = (latest[5], latest[3])
        try:
            attack_index = plan.index
            previous_feedback = plan.last_feedback
            # 공격 뒤 시점 복귀 중이면, 복귀 전 화면 중심을 기억해 복귀 후 프레임과 비교한다.
            attack_center = (plan.last_aim['center']
                             if plan.attack_pending and plan.attack_returning and plan.last_aim else None)
            completed_at = now
            if plan.future is not None:
                # HID 가 알려 준 실제 완료 시각을 우선 쓴다(DEVELOPMENT.md: 네이티브 완료 시각 우선).
                completed_at = plan.input_finished_at if plan.input_finished_at is not None else now
                self.trace_post_at = (completed_at, self.trace_input)
            sequence = plan.next_sequence(observation, now, mouse_ready=mouse_ready,
                                          keys_ready=keys_ready, retreat_view=retreat_view, scene=scene)
            if plan.last_feedback is not previous_feedback and latest and self.trace_dir is not None:
                self.trace.record(self.trace_dir, 'camera_feedback',
                                  input_id=self.trace_input, frame_id=latest[6]['frame_id'],
                                  **plan.last_feedback)
            # 다음 부대로 넘어갔으면(index 증가) 복귀 결과 확인을 예약한다.
            if attack_center is not None and plan.index > attack_index:
                plan.return_check = (self.trace_input, completed_at, attack_center)
            # 복귀 입력이 끝난 뒤 요청한 프레임에서 중심이 얼마나 움직였는지 기록한다(px, 1280×720 판독 좌표로 보인다).
            if plan.return_check and observation is not None:
                stamp, center, _ = observation
                input_id, after, before = plan.return_check
                if stamp > after and center is not None:
                    plan.return_check = None
                    self.trace.record(self.trace_dir, 'camera_after_return', input_id=input_id,
                                      frame_id=latest[6]['frame_id'], before=before,
                                      after=center, reference_home=plan.home_center, movement_px=dist(before, center),
                                      home_distance_px=dist(plan.home_center, center) if plan.home_center else None)
            if plan.retreat_stage == 'failed':
                self.trace_battle_decision(plan, 'retreat_unconfirmed', latest)
                self.log(plan.detail)
            if sequence:
                self.run_sequence(sequence, battle=True)
                plan.future = self.manual_future
                self.trace_input += 1
                self.trace_battle_decision(plan, 'input', latest, sequence)
                directory, input_id = self.trace_dir, self.trace_input

                def record_result(future):
                    """record_result 는 전투 입력의 HID 결과와 완료 시각을 plan 과 진단에 남깁니다.
                    다음 판단이 "입력이 끝난 뒤의 프레임"을 고르려면 Python 쪽 콜백 시각보다 정확한 네이티브 완료 시각이 필요합니다.
                    HID 결과 스레드에서 불리므로 plan.input_finished_at 을 다른 스레드에서 씁니다(락 없음).
                    """
                    completed_at = time.monotonic()
                    try:
                        sequence_result = future.result()
                        submitted_at = sequence_result.completed_monotonic
                        # 네이티브 시각이 현재보다 앞이고 60초 이내일 때만 믿는다(시계 기준이 다르거나 값이 비정상이면 버린다).
                        if submitted_at and 0 <= completed_at - submitted_at < 60:
                            completed_at = submitted_at
                        result = sequence_result.to_dict()
                    except Exception as error:
                        result = {'ok': False, 'error': str(error)}
                    # 이미 다음 입력으로 바뀌었으면 늦게 끝난 이전 입력의 시각으로 덮어쓰지 않는다.
                    if plan.future is future:
                        plan.input_finished_at = completed_at
                    if directory is not None:
                        self.trace.record(directory, 'input_result', input_id=input_id,
                                          completed_at=completed_at, result=result)

                plan.future.add_done_callback(record_result)
                self.log(plan.detail)
                self.battle_wait = None
            elif not plan.finished or plan.retreat_stage != 'failed':
                self.trace_battle_decision(plan, 'wait', latest)
                # 같은 대기 사유가 2초 넘게 이어지면 2초마다 한 번만 로그를 남긴다.
                wait = (battle_key, plan.detail)
                if self.battle_wait != wait:
                    self.battle_wait = wait
                    self.battle_wait_since = now
                elif now - self.battle_wait_since >= 2:
                    self.log(f'{plan.detail} · 영상: {latest[3] if latest else "프레임 없음"}')
                    self.battle_wait_since = now
        except Exception as error:
            # 제출 실패 등 예외는 전투 입력만 멈추고 Tk 루프는 살린다. 퇴각 중이었다면 실패로 표시해 재시도 경로로 보낸다.
            plan.detail = f'전투 입력 중단 · {error}'
            plan.attack_pending = False
            plan.pending_movement = None
            if plan.finished:
                plan.retreat_stage = 'failed'
            self.log(plan.detail)
            self.trace_battle_decision(plan, 'error', latest)
        self.battle_detail = f'{self.state.pattern} · {plan.detail}'

    def advance_video(self, mode, shot):
        """advance_video 는 현재 단계에 맞는 영상 요청을 설정하고, 쌓인 판독 결과로 전투 계획을 진행합니다.
        전투 단계마다 필요한 FPS·판독 종류가 달라 요청을 매 poll 마다 다시 정하고, 판독 결과가 현재 전투의 것인지 키로 확인합니다.
        mode: UI 의 영상 모드('자동'·'20 FPS'·'사진 한 장'·'무시'), shot: '사진 한 장' 요청 번호.
        반환: (표시 단계, 사유, 영상 연결 상태, 요청 FPS). Tk 스레드에서 불립니다.
        """
        w = self.state.world
        stage, _ = self.state.display()
        # 자동 모드 FPS: 접속·상태 확인·전투 대기 20, 전투종료 1장, 그 밖(전투 가능·불가)은 쉰다.
        automatic = {'전투 대기':20, '게임 접속 시도 중':20,
                     '전투 가능 상태 대기중':20, '전투종료':1}.get(stage, 0)
        rate = {'자동':automatic, '20 FPS':20, '사진 한 장':1, '무시':0}[mode]
        reading = None
        battle_key = (self.state, w.session, self.state.battle_number)
        battle_active = self.state.capturing and not self.state.connection_closed and w.battle
        # 전투 중에는 모드와 상관없이 전투 FPS 로 요청하고, 패턴 확정 전에는 미니맵 패턴, 뒤에는 카메라(부대 점) 판독을 요청한다.
        if battle_active:
            rate = BATTLE_FPS
            reading = 'camera' if self.state.pattern else 'pattern'
            if (self.battle_camera is not None and self.battle_camera.key == battle_key
                    and self.battle_camera.finished and self.battle_handled != battle_key):
                reading = 'retreat'
        key = (self.state, w.session, self.state.battle_number, stage, mode, shot)
        # '사진 한 장'은 shot 번호가 바뀔 때만 새 요청 키를 만든다. 키가 바뀌면 FrameInterpretation 이 새 요청으로 본다.
        if mode == '사진 한 장' and not reading:
            if self.single_request is None or self.single_request[0][-1] != shot:
                self.single_request = key, reading
            key, reading = self.single_request
        else:
            self.single_request = None
        now = time.monotonic()
        if self.rejection_recording is not None and now >= self.rejection_record_until:
            self.rejection_recording = None
            self.log('전투 불가 영상 저장 요청 종료')
        # 전투 불가 기록 중에는 다른 요청보다 기록 FPS 를 우선한다.
        if self.rejection_recording is not None:
            rate = REJECTION_RECORD_FPS
        self.frames.configure(key, rate, reading, self.rejection_recording,
                              self.rejection_record_until if self.rejection_recording is not None else 0)
        connection, latest, frames = self.frames.snapshot(drain=True)
        self.battle_feed_status = connection
        detail = latest[3] if latest else ''
        if battle_active and (self.battle_camera is None or self.battle_camera.key != battle_key):
            self.battle_camera = BattleCamera(battle_key, time.monotonic(), self.battle_inputs,
                                              entered_at=self.state.battle_entered_monotonic)
        # 지난 poll 이후 판독된 전투 프레임을 순서대로 모두 반영한다(없으면 최신 하나).
        for frame in frames or [latest]:
            trace_stage = ('전투' if self.state.pattern else '전투 패턴 읽기') if battle_active else stage
            self.trace_battle_frame(battle_key, trace_stage, frame, connection)
            if not battle_active or frame is None or frame[0][:3] != battle_key:
                continue
            plan = self.battle_camera
            if plan.finished or plan.timeout_reason:
                continue
            observation = (frame[5], *frame[4]) if frame[4] is not None else None
            # 패턴은 frame_input 이 연속 두 프레임에서 같을 때만 넘긴다. 처음 확정된 패턴으로 대상 부대를 고정한다.
            if frame[2] and plan.groups is None:
                pattern, direction, groups, allies = frame[2]
                # 내 부대 + 상대 두 부대 전투만 진행한다. 아니면 퇴각 사유로 둔다.
                if len(groups) != 2:
                    self.state.pattern = pattern
                    plan.timeout_reason = f'3부대 조건 불충족 · {pattern}'
                    continue
                if allies and observation is not None:
                    self.state.pattern = pattern
                    plan.set_pattern(direction, groups, allies, observation)
                    plan.last_progress = max(plan.last_progress, frame[5])
                    self.trace.record(self.trace_dir, 'candidates_locked', frame_id=frame[6]['frame_id'],
                                      me=direction, own_center=plan.own_center, groups=groups, target_order=plan.groups,
                                      candidate_groups={slot: group.copy() for slot, group in plan.candidate_groups.items()})
                    continue
            plan.observe(observation)
        stage, reason = self.state.display(detail)
        self.battle_detail = f'{stage} · {reason}' if reason else stage
        if battle_active:
            self.update_battle_camera(battle_key, latest)
        return stage, reason, connection, rate

    def apply_record(self, record):
        """apply_record 는 해석된 패킷 레코드 하나를 상태에 반영하고, 전투 거절·전투 불가·전투 종료에 반응합니다.
        상태 갱신(CharacterState.apply)만으로는 입력 중단·영상 기록 같은 부수 동작이 일어나지 않으므로 여기서 이어 붙입니다.
        record: packet_input 이 만든 dict(direction·server_port·session·unix_s·opcode·decoded). Tk 스레드에서 불립니다.
        """
        decoded = record.get('decoded') or {}
        kind = decoded.get('kind')
        direction = record.get('direction')
        # 캐릭터·맵이 바뀌면 출발 좌표가 무의미하므로 진행 중인 보정 기록만 취소한다.
        if self.corner and self.corner.active and direction=='S2C' and kind in ('map_transition_candidate','character_selection_candidate','player_id_candidate'):
            self.corner.cancel(); self.log('캐릭터/맵 변경으로 현재 기록만 취소 · 기존 기록 유지')
        end_evidence = self.state.apply(record)
        # 서버(8000)가 현재 세션에서 전투 거절 14 를 보내면 화면 한 장을 요청하고 모든 입력을 멈춘다.
        if (direction == 'S2C' and kind == 'battle_rejection_response' and decoded.get('code_raw') == 14
                and record.get('server_port') == 8000 and record.get('session') == self.state.world.session):
            self.frames.request_reason()
            if not self.rejection_paused:
                self.rejection_paused = True
                self.stop_inputs()
                self.log('전투 거절 14 · 입력 중단 · 게임에서 직접 확인한 뒤 자동 우클릭을 다시 켜세요.')
        # 클라이언트의 전투 불가 신호(C2S 0x30DE)는 20초 기록을 시작한다. 진행 중인 구간에 온 신호는 같은 기록에 포함한다.
        if record.get('server_port') == 8000 and direction == 'C2S' and kind == 'battle_rejection_notice_candidate':
            now = time.monotonic()
            if self.rejection_recording is None or now >= self.rejection_record_until:
                self.rejection_recording = time.time_ns()
                self.rejection_record_until = now + REJECTION_RECORD_SECONDS
                directory = self.video_trace.directory / f'rejection_{self.rejection_recording}'
                self.log(f'전투 불가 패킷 · {REJECTION_RECORD_FPS} FPS로 {REJECTION_RECORD_SECONDS}초 저장 · {directory}')
        if end_evidence:
            evidence = end_evidence['opcode'] or end_evidence['source']
            field_entity = end_evidence.get('field_entity')
            detail = f'일반 필드 몬스터 {field_entity:04X}' if field_entity is not None else '종료 패킷'
            self.log(f'전투 종료 판정 · {detail} · {evidence}')
            battle_key = (self.state, self.state.world.session, self.state.battle_number)
            if self.trace_dir is not None and self.trace_key == battle_key:
                self.trace.record(self.trace_dir, 'battle_end_packet', packet_time=record['unix_s'],
                                  **end_evidence)
        if self.corner: self.corner.observe(record,self.state.world,time.time())

    def advance(self):
        """advance 는 poll 마다 보정 기록·전투 계획 정리·수동 시퀀스 결과 처리·자동 우클릭 한 단계를 진행합니다.
        전투가 끝났거나 캡처가 멈춘 뒤에 남은 전투 입력이 계속 실행되지 않게 여기서 계획을 버리고 입력을 취소합니다.
        반환: Hunter 가 낸 상태 메시지(없으면 None). Tk 스레드에서 불립니다.
        """
        if self.corner and self.corner.active:
            self.corner.tick(self.state.world,time.time())
        if self.battle_camera is not None:
            active = (self.state, self.state.world.session, self.state.battle_number)
            if (self.battle_camera.key != active or not self.state.capturing
                    or self.state.connection_closed or not self.state.world.battle):
                future = self.battle_camera.future
                if future is not None and not future.done() and self.bluetooth.hid:
                    self.bluetooth.hid.cancel_sequence()
                self.battle_camera = None
        if self.manual_future and self.manual_future.done():
            try: self.log(json.dumps(self.manual_future.result().to_dict(),ensure_ascii=False))
            except Exception as error: self.log(f'시퀀스 오류: {error}')
            self.manual_future=None
        message=None
        try:
            # 수동(또는 전투) 시퀀스가 끝나 결과를 회수한 뒤에만 자동 우클릭을 진행한다(동시 실행 금지).
            if self.manual_future is None:
                message=self.hunter.tick(self.state,self.mapping,self.bluetooth.hid,self.ble_status,time.time(),time.monotonic())
            if message: self.log(message)
        except Exception as error:
            self.stop_inputs(); self.log(f'자동 입력 오류: {error}')
        return message

    def close_logs(self):
        """close_logs 는 영상 해석기와 진단 기록기를 닫고 열린 전투 진단에 종료를 남깁니다.
        앱 종료 때 대기열에 남은 JPEG·로그를 최대한 쓰려고 수신 영상 기록은 3초까지 기다립니다.
        """
        self.frames.close()
        if self.trace_dir is not None:
            self.trace.record(self.trace_dir, 'end', stage='앱 종료', dropped=self.trace.dropped)
        self.trace.close()
        self.video_trace.close(timeout=3)

    def entity_rows(self, now):
        """entity_rows 는 UI 객체 목록의 한 행씩 (ID, 표시값 튜플)을 만듭니다.
        자동 우클릭이 왜 그 객체를 고르지 않는지 사용자가 보도록 Hunter 와 같은 제외 판정과 클릭 가능 범위 검사를 그대로 씁니다.
        now: time.time() 초. 표시값: (분류, 게임 좌표, 내 기준 차이, 예상 화면 좌표, 수신 경과, 클릭 판정).
        """
        w = self.state.world
        own = w.entities.get(w.player)
        for ident,entity in list(w.entities.items()):
            if entity.x is None or entity.y is None: continue
            delta=''; screen='보정 필요'
            if own and own.x is not None:
                delta=f'{entity.x-own.x}, {entity.y-own.y}'
                try:
                    # 목록 표시는 범위 밖이어도 좌표를 보여 주려고 범위 검사를 끄고, '밖' 표시만 붙인다.
                    xy=self.mapping.project(own.x,own.y,entity.x,entity.y,check_bounds=False)
                    screen=str(xy)
                    left,top,right,bottom=self.mapping.viewport
                    if not (left<=xy[0]<right and top<=xy[1]<bottom): screen+=' 밖'
                except ValueError: screen='화면 밖 / 미보정'
            if ident == w.player:
                category = '내 캐릭터'
            elif is_monster(entity) and not is_typed_monster(entity):
                category = '몬스터 · 유형 미분류'
            else:
                category = f'{entity.type_code or 0:02X}'
            # eligible 은 이름과 달리 제외 사유 문자열이다(None 이면 후보).
            eligible = exclusion_reason(w, ident, entity, now) or self.hunter.excluded_type(monster_type(entity))
            if eligible is None and own and own.x is not None and own.y is not None:
                try:
                    self.mapping.click_target(own.x,own.y,entity.x,entity.y)
                except ValueError as error:
                    eligible = str(error)
            eligible = eligible or '클릭 후보'
            values=(category,f'{entity.x}, {entity.y}',delta,screen,f'{max(0,now-entity.seen):.1f}초',eligible)
            yield ident, values
