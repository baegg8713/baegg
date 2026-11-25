"""Application decisions and state, independent from the Tk widgets."""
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

REJECTION_RECORD_FPS = 20
REJECTION_RECORD_SECONDS = 20


class DecisionRuntime:
    def __init__(self, config, log_dir, events, bluetooth, log):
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
        if self.mapping.viewport != [240,0,1680,1080]:
            self.mapping=ScreenMapping(y_offset=self.mapping.y_offset)
            self.events.put(('log','기존 보정을 해제했습니다. 레터박스 영역 (240,0)~(1680,1080) 기준으로 다시 보정하세요.'))
        if self.records_path.exists():
            try: self.corner.load(self.records_path)
            except Exception as error: self.events.put(('log',f'이동 기록 읽기 실패: {error}'))
        self.battle_camera = None
        self.trace = BattleTrace(self.log_dir/'battle_diagnostics', self.events)
        self.video_trace = BattleTrace(self.log_dir/'video_rx', self.events, manifest='frames.jsonl')
        self.rejection_recording = None
        self.rejection_record_until = 0
        self.rejection_paused = False
        self.trace_key = None
        self.trace_dir = None
        self.trace_frame = None
        self.trace_decision = None
        self.trace_input = 0
        self.trace_post_at = None
        self.trace_rate = None
        self.battle_wait = None
        self.battle_wait_since = 0
        self.battle_handled = None
        self.frames = FrameInterpretation(self.archive_received_frame, self.save_rejection_reason)

    def start_capture(self):
        self.state = CharacterState()
        self.state.capturing = True
        self.rejection_recording = None

    def start_hunting(self, min_satiety):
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
        if self.state.world.battle:
            self.battle_handled = (self.state, self.state.world.session, self.state.battle_number)
            if self.trace_dir is not None:
                self.trace.record(self.trace_dir, 'stop_inputs', battle_number=self.state.battle_number)
        self.hunter.stop(self.bluetooth.hid)

    def start_corner(self):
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
        if not self.state.capturing:
            raise ValueError('캡처가 중지되어 있습니다.')
        self.corner.finish(self.state.world, time.time())
        self.corner.save(self.records_path)

    def apply_corner(self):
        self.stop_inputs()
        self.corner.apply(self.mapping)
        self.mapping.save(self.map_path)

    def set_click_offset(self, offset):
        self.stop_inputs()
        self.mapping.y_offset = offset
        self.mapping.save(self.map_path)

    def reset_mapping(self):
        self.corner.cancel()
        self.stop_inputs()
        self.mapping = ScreenMapping()
        self.map_path.unlink(missing_ok=True)

    def preview_target(self, ident):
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
        if self.closing: raise ValueError('종료 중입니다.')
        if self.rejection_paused: raise ValueError('게임에서 직접 확인한 뒤 자동 우클릭을 다시 켜세요.')
        if self.corner and self.corner.active: raise ValueError('좌상단 보정을 완료하거나 취소하세요.')
        if self.hunter.enabled and not battle: raise ValueError('자동 우클릭을 먼저 끄세요.')
        if self.hunter.future is not None and not self.hunter.future.done(): raise ValueError('자동 입력 중단 완료를 기다리세요.')
        if self.manual_future and not self.manual_future.done(): raise ValueError('다른 시퀀스 실행 중입니다.')
        if not self.ble_status.get('running'): raise ValueError('블루투스 연결을 먼저 시작하세요.')
        steps=validate_sequence(sequence,1920,1080)
        needs_mouse=any(s.name in ('goto','click','mousedown','mouseup') for s in steps)
        needs_keys=any(s.name in ('keyboard','keyboard_string','keydown','keyup') for s in steps)
        if needs_mouse and not self.ble_status.get('absolute_mouse'): raise ValueError('BLE 마우스 연결 대기 중입니다.')
        if needs_keys and not self.ble_status.get('keyboard'): raise ValueError('BLE 키보드 연결 대기 중입니다.')
        self.manual_future=self.bluetooth.hid.submit_sequence(sequence, jitter=not (battle or self.state.world.battle))
        self.log('시퀀스 실행 시작')

    def archive_received_frame(self, recording, jpg, timing):
        name = f'{timing["sequence"]:08d}_{timing["sender_ns"]}.jpg'
        directory = self.video_trace.directory / f'rejection_{recording}'
        self.video_trace.record(directory, 'received', image=jpg, image_name=name, **timing)

    def save_rejection_reason(self, jpg):
        path = self.log_dir / '14' / 'reason.png'
        temporary = path.with_suffix('.tmp')
        try:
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
            self.events.put(('log', f'전투 거절 14 사진 저장 실패 · {error}'))
            return
        try:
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
        if stage not in ('전투 패턴 읽기', '전투'):
            if self.trace_dir is not None:
                self.trace.record(self.trace_dir, 'end', stage=stage, dropped=self.trace.dropped)
                self.trace_dir = None
            return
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
        if stamp - first >= 1:
            interval = stamp - first
            missing = timing['frame_id'] - first_id + 1 - count
            self.trace.record(self.trace_dir, 'frame_rate', expected_fps=BATTLE_FPS,
                              request_hz=round((timing['frame_id'] - first_id) / interval, 2),
                              ui_fps=round((count - 1) / interval, 2), camera_frames=valid, skipped=missing,
                              from_frame=first_id, to_frame=timing['frame_id'], sample_seconds=round(interval, 3))
            first, first_id, count, valid = stamp, timing['frame_id'], 1, int(camera is not None)
        self.trace_rate = (first, first_id, count, valid)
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
        plan = self.battle_camera
        if (plan is None or plan.key != battle_key or self.battle_handled == battle_key
                or self.closing or self.rejection_paused):
            return
        self.battle_detail = f'{self.state.pattern} · {plan.detail}'
        now = time.monotonic()
        if plan.retreat_stage == 'failed' and plan.finished and not plan.retry_retreat_at_limit(now):
            return
        trigger = plan.retreat_trigger(now)
        if trigger and not plan.retreat_request_logged:
            plan.timeout_reason = trigger
            plan.retreat_request_logged = True
            self.trace_battle_decision(plan, 'watchdog', latest)
            self.log(plan.timeout_reason)
            pending = (plan.future, self.manual_future, self.hunter.future)
            if self.bluetooth.hid and any(f is not None and not f.done() for f in pending):
                self.bluetooth.hid.cancel_sequence()
        if plan.future is not None and not plan.future.done():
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
        if self.state.dead and not (plan.finished or plan.timeout_reason):
            return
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
            attack_center = (plan.last_aim['center']
                             if plan.attack_pending and plan.attack_returning and plan.last_aim else None)
            completed_at = now
            if plan.future is not None:
                completed_at = plan.input_finished_at if plan.input_finished_at is not None else now
                self.trace_post_at = (completed_at, self.trace_input)
            sequence = plan.next_sequence(observation, now, mouse_ready=mouse_ready,
                                          keys_ready=keys_ready, retreat_view=retreat_view, scene=scene)
            if plan.last_feedback is not previous_feedback and latest and self.trace_dir is not None:
                self.trace.record(self.trace_dir, 'camera_feedback',
                                  input_id=self.trace_input, frame_id=latest[6]['frame_id'],
                                  **plan.last_feedback)
            if attack_center is not None and plan.index > attack_index:
                plan.return_check = (self.trace_input, completed_at, attack_center)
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
                    completed_at = time.monotonic()
                    try:
                        sequence_result = future.result()
                        submitted_at = sequence_result.completed_monotonic
                        if submitted_at and 0 <= completed_at - submitted_at < 60:
                            completed_at = submitted_at
                        result = sequence_result.to_dict()
                    except Exception as error:
                        result = {'ok': False, 'error': str(error)}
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
                wait = (battle_key, plan.detail)
                if self.battle_wait != wait:
                    self.battle_wait = wait
                    self.battle_wait_since = now
                elif now - self.battle_wait_since >= 2:
                    self.log(f'{plan.detail} · 영상: {latest[3] if latest else "프레임 없음"}')
                    self.battle_wait_since = now
        except Exception as error:
            plan.detail = f'전투 입력 중단 · {error}'
            plan.attack_pending = False
            plan.pending_movement = None
            if plan.finished:
                plan.retreat_stage = 'failed'
            self.log(plan.detail)
            self.trace_battle_decision(plan, 'error', latest)
        self.battle_detail = f'{self.state.pattern} · {plan.detail}'

    def advance_video(self, mode, shot):
        w = self.state.world
        stage, _ = self.state.display()
        automatic = {'전투 대기':20, '게임 접속 시도 중':20,
                     '전투 가능 상태 대기중':20, '전투종료':1}.get(stage, 0)
        rate = {'자동':automatic, '20 FPS':20, '사진 한 장':1, '무시':0}[mode]
        reading = None
        battle_key = (self.state, w.session, self.state.battle_number)
        battle_active = self.state.capturing and not self.state.connection_closed and w.battle
        if battle_active:
            rate = BATTLE_FPS
            reading = 'camera' if self.state.pattern else 'pattern'
            if (self.battle_camera is not None and self.battle_camera.key == battle_key
                    and self.battle_camera.finished and self.battle_handled != battle_key):
                reading = 'retreat'
        key = (self.state, w.session, self.state.battle_number, stage, mode, shot)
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
        for frame in frames or [latest]:
            trace_stage = ('전투' if self.state.pattern else '전투 패턴 읽기') if battle_active else stage
            self.trace_battle_frame(battle_key, trace_stage, frame, connection)
            if not battle_active or frame is None or frame[0][:3] != battle_key:
                continue
            plan = self.battle_camera
            if plan.finished or plan.timeout_reason:
                continue
            observation = (frame[5], *frame[4]) if frame[4] is not None else None
            if frame[2] and plan.groups is None:
                pattern, direction, groups, allies = frame[2]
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
        decoded = record.get('decoded') or {}
        kind = decoded.get('kind')
        direction = record.get('direction')
        if self.corner and self.corner.active and direction=='S2C' and kind in ('map_transition_candidate','character_selection_candidate','player_id_candidate'):
            self.corner.cancel(); self.log('캐릭터/맵 변경으로 현재 기록만 취소 · 기존 기록 유지')
        end_evidence = self.state.apply(record)
        if (direction == 'S2C' and kind == 'battle_rejection_response' and decoded.get('code_raw') == 14
                and record.get('server_port') == 8000 and record.get('session') == self.state.world.session):
            self.frames.request_reason()
            if not self.rejection_paused:
                self.rejection_paused = True
                self.stop_inputs()
                self.log('전투 거절 14 · 입력 중단 · 게임에서 직접 확인한 뒤 자동 우클릭을 다시 켜세요.')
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
            if self.manual_future is None:
                message=self.hunter.tick(self.state,self.mapping,self.bluetooth.hid,self.ble_status,time.time(),time.monotonic())
            if message: self.log(message)
        except Exception as error:
            self.stop_inputs(); self.log(f'자동 입력 오류: {error}')
        return message

    def close_logs(self):
        self.frames.close()
        if self.trace_dir is not None:
            self.trace.record(self.trace_dir, 'end', stage='앱 종료', dropped=self.trace.dropped)
        self.trace.close()
        self.video_trace.close(timeout=3)

    def entity_rows(self, now):
        w = self.state.world
        own = w.entities.get(w.player)
        for ident,entity in list(w.entities.items()):
            if entity.x is None or entity.y is None: continue
            delta=''; screen='보정 필요'
            if own and own.x is not None:
                delta=f'{entity.x-own.x}, {entity.y-own.y}'
                try:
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
            eligible = exclusion_reason(w, ident, entity, now) or self.hunter.excluded_type(monster_type(entity))
            if eligible is None and own and own.x is not None and own.y is not None:
                try:
                    self.mapping.click_target(own.x,own.y,entity.x,entity.y)
                except ValueError as error:
                    eligible = str(error)
            eligible = eligible or '클릭 후보'
            values=(category,f'{entity.x}, {entity.y}',delta,screen,f'{max(0,now-entity.seen):.1f}초',eligible)
            yield ident, values
