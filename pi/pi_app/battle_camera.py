"""Plan camera movement and mouse-targeted attacks from fresh battle frames."""
from collections import deque
from math import dist
from statistics import median

from .battle_inputs import BattleInputs, at_aim, join_steps, resolve_start
from .battle_vision import (
    FRAME_CENTER, VIEWPORT_SCALE, attack_cursor, desktop_cursor, mean_point, project_target, visible_enemy_group,
)
from .frame_analysis import RETREAT_DIALOG, RETREAT_MENU, RETREAT_NO_OVERLAY


# A broad area around the middle of the battle view leaves room for tall
# sprites and projection error. Search stops once the monster is visible.
SEARCH_VIEW = ((320, 960), (210, 500))
GROUP_TRACK_RADIUS = 18
GROUP_ASSIGNMENT_MARGIN = .75
BATTLE_FPS = 10
BATTLE_LIMIT_SECONDS = 16
BATTLE_STALL_SECONDS = 6
ARROW_AXES = {'right': (0, 1), 'left': (0, -1), 'down': (1, 1), 'up': (1, -1)}
SEARCH_ARROWS = ('left', 'right', 'up', 'down', 'right', 'left', 'down', 'up')
CAMERA_SETTLE = .035
NO_MOVEMENT_TIMEOUT = .24
MIN_MOVEMENT = .75
FRAME_MAX_AGE = .6
AIM_FRAME_MAX_AGE = .20
RETREAT_FRAME_TIMEOUT = 1.0
RETREAT_ATTEMPTS = 2


def arrow_pulse(arrow, hold_ms):
    return [{'keydown': arrow}, {'wait': hold_ms}, {'keyup': arrow}]


def movement_rate(rates, arrow):
    coordinate, sign = ARROW_AXES[arrow]
    return rates.get(arrow) or next((rates[key] for key, value in ARROW_AXES.items()
                                     if value == (coordinate, -sign) and key in rates), None)


def plan_approach(projected, rates, blocked, hold_ms, *, search_closer=False):
    """Nudge the predicted target into the visible area, with room at the edges."""
    candidates = []
    for arrow, (coordinate, sign) in ARROW_AXES.items():
        origin = FRAME_CENTER[coordinate]
        low, high = (origin - 80, origin + 80) if search_closer else SEARCH_VIEW[coordinate]
        edge = high if sign > 0 else low
        overflow = (projected[coordinate] - edge) * sign / VIEWPORT_SCALE[coordinate]
        if overflow <= 0:
            continue
        rate = movement_rate(rates, arrow)
        progress = min(overflow, rate * hold_ms) if rate else overflow
        candidates.append((arrow in blocked, -overflow, -progress, arrow, rate))
    if candidates:
        _, _, _, arrow, rate = min(candidates)
        return arrow, hold_ms, rate


class BattleCamera:
    def __init__(self, key, now, settings=None, *, entered_at=None):
        self.key = key
        self.battle_deadline = (now if entered_at is None else entered_at) + BATTLE_LIMIT_SECONDS
        self.settings = settings if settings is not None else BattleInputs()
        self.direction = None
        self.groups = None
        self.own_center = None
        self.allies = ()
        self.index = 0
        self.target = None
        self.approach = None
        self.candidate_groups = {}
        self.tracked_at = 0
        self.last_aim = None
        self.started = False
        self.finished = False
        self.future = None
        self.input_finished_at = None
        self.after = 0
        self.rates = {}
        self.pending_movement = None
        self.last_feedback = None
        self.blocked_arrows = set()
        self.hidden_since = None
        self.return_check = None
        self.home_center = None
        self.retreat_stage = None
        self.retreat_attempts = 0
        self.retreat_sent_at = 0
        self.retreat_input_ok = False
        self.last_progress = now if entered_at is None else entered_at
        self.attack_pending = False
        self.attack_sequence = None
        self.attack_started = False
        self.attack_retries = 0
        self.attack_returning = False
        self.timeout_reason = None
        self.retreat_request_logged = False
        self.retreat_at_limit = False
        self.search_index = 0
        self.center_seen = False
        self.detail = '전투 패턴 읽기'

    def set_pattern(self, direction, groups, allies, observation=None):
        self.direction = direction
        remaining = [slot for slot in (3, 6, 9, 12) if slot in groups and slot != direction]
        self.groups = tuple(sorted(remaining, key=lambda slot: ((slot - direction) % 12 == 6,
                                                              (slot - direction) % 12)))
        if observation is None:
            return
        stamp, center, opening = observation
        self.tracked_at = stamp
        self.home_center = center
        self.center_seen = center is not None
        self.allies = tuple(allies or opening.get(direction, ()))
        if not self.allies:
            return
        self.own_center = mean_point(self.allies)
        for slot in self.groups:
            points = tuple(opening.get(slot, ()))
            if points:
                self.candidate_groups[slot] = {'candidates': points, 'guide': mean_point(points),
                                               'points': points, 'reference': points}

    def observe(self, observation):
        """Follow whole formations as their dots cross minimap sectors."""
        if observation is None:
            return
        stamp, center, groups = observation
        if stamp <= self.tracked_at:
            return
        self.tracked_at = stamp
        self.center_seen |= center is not None
        if self.home_center is None:
            self.home_center = center
        if not self.candidate_groups:
            return
        references = {slot: group['reference'] for slot, group in self.candidate_groups.items()}
        references[self.direction] = self.allies
        seen = {slot: [] for slot in references}
        for sector, points in groups.items():
            for point in points:
                ranked = sorted((min(dist(point, old) for old in cloud), slot)
                                for slot, cloud in references.items())
                nearest, owner = ranked[0]
                if nearest > GROUP_TRACK_RADIUS:
                    continue
                nearby = [slot for distance, slot in ranked if distance - nearest < GROUP_ASSIGNMENT_MARGIN]
                if len(nearby) == 1 or sector in nearby:
                    seen[owner if len(nearby) == 1 else sector].append(point)
        self.allies = tuple(seen[self.direction]) or self.allies
        for slot, group in self.candidate_groups.items():
            group['points'] = points = tuple(seen[slot])
            if points:
                group['reference'] = points
                group['guide'] = mean_point(points)

    def measure_movement(self, stamp, center):
        arrow, hold_ms, before, before_stamp = self.pending_movement
        axis, sign = ARROW_AXES[arrow]
        delta = tuple(b - a for a, b in zip(before, center))
        movement = delta[axis] * sign
        usable = (movement >= MIN_MOVEMENT
                  and abs(delta[1 - axis]) <= max(3, movement * .5))
        if not usable and stamp < self.after + NO_MOVEMENT_TIMEOUT:
            return False
        sample = movement / hold_ms if usable else None
        if usable:
            self.rates.setdefault(arrow, deque(maxlen=3)).append(sample)
            self.blocked_arrows.clear()
            group = self.candidate_groups.get(self.groups[self.index]) if self.groups else None
            if group and dist(before, group['guide']) - dist(center, group['guide']) >= MIN_MOVEMENT:
                self.last_progress = max(stamp, self.last_progress)
        else:
            self.blocked_arrows.add(arrow)
        self.last_feedback = {
            'arrow': arrow, 'hold_ms': hold_ms, 'before': before, 'after': center, 'delta': delta,
            'before_requested_at': before_stamp, 'after_requested_at': stamp,
            'sample_px_per_ms': sample, 'rates_px_per_ms': self.movement_rates(),
            'sample_px_per_press': movement if usable else None,
        }
        self.pending_movement = None
        return True

    def movement_rates(self):
        return {key: median(values) for key, values in self.rates.items()}

    def retreat_input_ready(self, stage, mouse_ready, keys_ready):
        commands = {next(iter(step)) for step in self.settings.data['retreat'][stage]}
        return ((mouse_ready or not commands.intersection({'goto', 'click', 'mousedown', 'mouseup'}))
                and (keys_ready or not commands.intersection({'keyboard', 'keyboard_string', 'keydown', 'keyup'})))

    def finish(self, reason, now, *, mouse_ready=True, keys_ready=True):
        if not self.retreat_input_ready('open', mouse_ready, keys_ready):
            self.detail = f'{reason} · 퇴각 입력 장치 연결 대기'
            return None
        self.finished = True
        self.retreat_at_limit |= now >= self.battle_deadline
        self.attack_pending = False
        self.pending_movement = None
        return self.send_retreat_step('open', now, reason)

    def retry_retreat_at_limit(self, now):
        if self.retreat_stage != 'failed' or self.retreat_at_limit or now < self.battle_deadline:
            return False
        self.finished = False
        self.timeout_reason = f'전투 진입 후 {BATTLE_LIMIT_SECONDS}초 경과 · 퇴각 재시도'
        self.retreat_request_logged = False
        return True

    def send_retreat_step(self, stage, now, detail):
        self.retreat_attempts = self.retreat_attempts + 1 if self.retreat_stage == stage else 1
        self.retreat_stage = stage
        self.retreat_sent_at = now
        self.retreat_input_ok = False
        self.detail = detail
        return self.settings.data['retreat'][stage].copy()

    def next_retreat(self, observation, now, mouse_ready, keys_ready):
        stage = self.retreat_stage
        if stage == 'failed':
            return None
        after = max(self.after, self.retreat_sent_at)
        status = None
        if observation is not None:
            stamp, view = observation
            if stamp > after and now - stamp <= FRAME_MAX_AGE:
                status = view
        elapsed = now - after
        if elapsed < self.settings.data['retreat_gap_ms'] / 1000:
            return None
        if stage != 'confirm' and status == RETREAT_DIALOG:
            if self.retreat_input_ready('confirm', mouse_ready, keys_ready):
                return self.send_retreat_step('confirm', now, '퇴각 확인창 감지 · Enter')
            self.detail = '퇴각 확인창 감지 · 입력 장치 연결 대기'
            return None
        if stage == 'open' and status == RETREAT_MENU:
            if self.retreat_input_ready('click', mouse_ready, keys_ready):
                return self.send_retreat_step('click', now, '퇴각 메뉴 감지 · 중앙 좌클릭')
            self.detail = '퇴각 메뉴 감지 · 입력 장치 연결 대기'
            return None
        if elapsed < (2 if stage == 'confirm' else RETREAT_FRAME_TIMEOUT):
            return None
        # A watchdog can fire while the video is unavailable. Advance only
        # after the preceding escape or click was accepted by the HID worker.
        fallback = {'open': ('click', '중앙 좌클릭'), 'click': ('confirm', 'Enter')}.get(stage)
        if status is None and fallback and self.retreat_input_ok and self.timeout_reason:
            next_stage, label = fallback
            if self.retreat_input_ready(next_stage, mouse_ready, keys_ready):
                return self.send_retreat_step(next_stage, now, f'퇴각 화면 수신 시간 초과 · {label}')
            self.detail = f'퇴각 화면 수신 시간 초과 · {label} 입력 장치 연결 대기'
            return None
        if self.retreat_attempts < RETREAT_ATTEMPTS:
            if not self.retreat_input_ok and status is None and self.retreat_input_ready(stage, mouse_ready, keys_ready):
                return self.send_retreat_step(stage, now, '퇴각 입력 실패 · 같은 단계 재시도')
            if stage == 'open' and status == RETREAT_NO_OVERLAY and self.retreat_input_ready(stage, mouse_ready, keys_ready):
                return self.send_retreat_step('open', now, '퇴각 메뉴 미검출 · Esc 재시도')
            if stage == 'click' and status == RETREAT_MENU and self.retreat_input_ready(stage, mouse_ready, keys_ready):
                return self.send_retreat_step('click', now, '퇴각 메뉴가 열려 있음 · 좌클릭 재시도')
            if stage == 'confirm' and status == RETREAT_DIALOG and self.retreat_input_ready(stage, mouse_ready, keys_ready):
                return self.send_retreat_step('confirm', now, '퇴각 확인창이 열려 있음 · Enter 재시도')
        self.retreat_stage = 'failed'
        if not keys_ready and status == RETREAT_DIALOG:
            self.detail = '퇴각 실패 · 확인창 감지 후 BLE 키보드 연결 대기 시간 초과'
        elif stage in ('open', 'click') and status == RETREAT_MENU and not mouse_ready:
            self.detail = '퇴각 실패 · 메뉴 확인 후 BLE 마우스 연결 대기 시간 초과'
        elif status is None and stage != 'confirm':
            self.detail = '퇴각 실패 · 입력 후 유효한 화면을 받지 못함'
        else:
            self.detail = {'open': '퇴각 실패 · Esc 입력 후 시스템 메뉴 미검출',
                           'click': '퇴각 실패 · 좌클릭 후 확인창 미검출',
                           'confirm': '퇴각 결과 미확인 · Enter 후 전투 종료 패킷 없음'}[stage]
        return None

    def stalled(self, now):
        return not self.finished and now >= self.last_progress + BATTLE_STALL_SECONDS

    def retreat_trigger(self, now):
        if self.finished:
            return None
        if self.timeout_reason:
            return self.timeout_reason
        if now >= self.battle_deadline:
            return f'전투 진입 후 {BATTLE_LIMIT_SECONDS}초 경과'
        if self.stalled(now):
            return f'{BATTLE_STALL_SECONDS}초간 진행 없음 · {self.detail}'
        return None

    def remaining_attack_steps(self, result):
        sequence = self.attack_sequence
        completed = result.steps_completed
        if any(report['step'] == completed and report['accepted'] and report['pressed']
               for report in getattr(result, 'reports', ())):
            # The transport sent the press, even if the step later failed on key-up.
            completed += 1
        effect = {'keyboard', 'keydown', 'click', 'mousedown', 'keyboard_string'}
        self.attack_started |= any(effect.intersection(step) for step in sequence[:completed])
        if not self.attack_started:
            return None
        remaining = sequence[completed:]
        for step in remaining:
            if 'goto' in step:
                break
            if {'click', 'mousedown', 'mouseup'}.intersection(step):
                position = next(step for step in reversed(sequence[:completed]) if 'goto' in step)
                remaining = join_steps([position], remaining)
                break
        return remaining

    def next_sequence(self, observation, now, *, mouse_ready=True, keys_ready=True, retreat_view=None, scene=None):
        trigger = self.retreat_trigger(now)
        if trigger:
            self.timeout_reason = trigger
        if self.future is not None:
            if not self.future.done():
                return None
            future, self.future = self.future, None
            completed_at = self.input_finished_at if self.input_finished_at is not None else now
            self.input_finished_at = None
            self.after = max(self.after, completed_at)
            if trigger:
                return self.finish(f'{trigger} · Esc', now, mouse_ready=mouse_ready, keys_ready=keys_ready)
            result = future.result()
            if self.finished:
                self.retreat_input_ok = result.ok
                waiting = {'open': '시스템 메뉴', 'click': '확인창', 'confirm': '전투 종료 패킷'}
                name = waiting[self.retreat_stage]
                prefix = '퇴각 입력 실패' if not result.ok else '퇴각'
                self.detail = f'{prefix} · {name} 확인 대기'
                return self.next_retreat(retreat_view, now, mouse_ready, keys_ready)
            if not result.ok:
                self.pending_movement = None
                self.detail = 'BLE 입력 실패 · 새 미니맵 대기'
                repeat = self.remaining_attack_steps(result) if self.attack_pending else None
                if repeat is None:
                    self.attack_pending = False
                    self.attack_sequence = None
                    return None
                if repeat:
                    if self.attack_retries >= 2:
                        return self.finish('공격 후 남은 입력 실패 · 퇴각', now,
                                           mouse_ready=mouse_ready, keys_ready=keys_ready)
                    self.attack_retries += 1
                    self.attack_sequence = repeat
                    self.detail = '공격 이후 남은 입력 재시도'
                    return repeat
            if self.attack_pending:
                self.index += 1
                self.attack_pending = False
                self.attack_sequence = None
                self.target = self.approach = None
                self.last_aim = None
                self.hidden_since = None
                self.blocked_arrows.clear()
                self.last_progress = now
                self.detail = '시점 복귀 입력 완료 · 새 프레임 대기' if self.attack_returning else '마지막 공격 대기 완료'
            else:
                self.detail = '입력 완료 · 새 프레임 대기'
        if self.finished:
            return self.next_retreat(retreat_view, now, mouse_ready, keys_ready)
        if trigger:
            return self.finish(f'{trigger} · Esc', now, mouse_ready=mouse_ready, keys_ready=keys_ready)
        self.observe(observation)
        if self.attack_pending:
            return None
        if not self.groups and not self.center_seen and observation is not None:
            stamp, center, _ = observation
            if self.after < stamp and now - stamp <= FRAME_MAX_AGE and center is None:
                self.after = stamp
                arrow = SEARCH_ARROWS[self.search_index % len(SEARCH_ARROWS)]
                self.search_index += 1
                self.detail = f'흰 사각형 탐색 · {arrow} ({self.search_index})'
                hold_ms = self.settings.data['targets'][0]['pan_ms']
                return arrow_pulse(arrow, hold_ms)
        if not self.groups:
            self.detail = '전투 패턴 읽기' if self.groups is None else '미니맵에서 상대 부대 확인 대기'
            return None
        if self.index == len(self.groups):
            return self.finish('모든 대상 처리 완료 · Esc', now, mouse_ready=mouse_ready, keys_ready=keys_ready)
        if not self.started:
            if not mouse_ready:
                self.detail = '전투 시작 · BLE 마우스 연결 대기'
                return None
            self.started = True
            self.detail = f'{self.direction}시 · 전투 시작 시퀀스'
            return resolve_start(self.settings.data['start'], self.direction)

        direction = self.groups[self.index]
        inputs = self.settings.data['targets'][self.index]
        if observation is None:
            return None
        captured_after, center, _ = observation
        if captured_after <= self.after:
            return None
        if now - captured_after > FRAME_MAX_AGE:
            self.detail = f'{direction}시 · 프레임이 600ms 이상 지연됨'
            return None
        if center is None:
            self.detail = f'{direction}시 · 흰 테두리 전체 확인 대기'
            return None
        waiting_for_motion = False
        if self.pending_movement:
            before_stamp = self.pending_movement[3]
            if self.after <= before_stamp or captured_after <= self.after + CAMERA_SETTLE:
                self.detail = f'{direction}시 · 화살표 입력 후 시점 확인 대기'
                return None
            waiting_for_motion = not self.measure_movement(captured_after, center)
        if waiting_for_motion:
            self.detail = f'{direction}시 · 화살표 입력 후 시점 확인 대기'
            return None
        self.after = captured_after
        group = self.candidate_groups.get(direction)
        self.last_aim = {'direction': direction, 'center': center, 'own_center': self.own_center,
                         'health_bars': len(scene.bars) if scene is not None else 0}
        if group is None:
            self.detail = f'{direction}시 · 진입 프레임에서 후보군 미검출'
            return None
        guide = group['guide']
        self.last_aim.update(candidate_points=group['candidates'], minimap_guide=guide,
                             live_group_points=group['points'])
        if scene is not None and scene.center_overlay:
            self.detail = f'{direction}시 · 화면 중앙 가림 · 조준 대기'
            return None
        excluded = self.allies + tuple(point for slot, other in self.candidate_groups.items() if slot != direction
                                       for point in other['reference'])
        visual = visible_enemy_group(scene, center, group['reference'], excluded)
        if visual is None:
            if self.hidden_since is None:
                self.hidden_since = captured_after
            projected = project_target(center, guide)
            self.last_aim['projected_group_guide'] = projected
            move = plan_approach(projected, self.movement_rates(), self.blocked_arrows, inputs['pan_ms'],
                                 search_closer=captured_after - self.hidden_since >= 2 / BATTLE_FPS)
            if move is None:
                self.detail = f'{direction}시 · 후보군 화면 내 체력바 확인 대기'
                return None
            return self.move_camera(move, center, captured_after, direction, now)

        self.hidden_since = None
        own_screen = project_target(center, self.own_center)
        lead_px = inputs['lead_px']
        desktop_target = desktop_cursor(visual.center)
        x, y = attack_cursor(own_screen, visual.center, lead_px)
        self.last_aim.update(target=visual.position, matched_health_bars=[bar.rect for bar in visual.bars],
                             screen_target=visual.center,
                             desktop_target=desktop_target, desktop_aim=(x, y), lead_px=lead_px,
                             applied_lead_px=round(dist(desktop_target, (x, y)), 1),
                             aim_segment=(own_screen, visual.center),
                             screen_roi_age_ms=round((now - captured_after) * 1000, 1),
                             association_error_minimap_px=round(visual.association_error, 2))
        if now - captured_after > AIM_FRAME_MAX_AGE:
            self.detail = f'{direction}시 · 최신 전투 화면 대기'
            return None
        if not mouse_ready:
            self.detail = f'{direction}시 · 마우스 조준을 위한 BLE 마우스 연결 대기'
            return None
        self.target = visual.position
        self.approach = tuple(target - own for target, own in zip(self.target, self.own_center))
        self.pending_movement = None
        self.attack_pending = True
        self.last_progress = now
        self.attack_returning = bool(inputs['return']) and self.index + 1 < len(self.groups)
        sequence = at_aim(inputs['attack'], (x, y))
        self.detail = f'{self.index + 1}번째 · {direction}시 · 앞 {lead_px}px ({x},{y}) · 공격 시퀀스'
        if self.attack_returning:
            sequence = join_steps(sequence, inputs['return'])
            self.detail += ' → 시점 복귀'
        self.attack_sequence = sequence
        self.attack_started = False
        self.attack_retries = 0
        return sequence

    def move_camera(self, move, center, stamp, direction, now):
        arrow, hold_ms, rate = move
        self.pending_movement = arrow, hold_ms, center, stamp
        self.last_aim.update(arrow=arrow, hold_ms=hold_ms, rate_px_per_ms=rate,
                             rates_px_per_ms=self.movement_rates(), steering='미니맵으로 시야 확보')
        self.detail = f'{direction}시 · 대상이 보이도록 {arrow} {hold_ms}ms → 새 프레임 확인'
        return arrow_pulse(arrow, hold_ms)
