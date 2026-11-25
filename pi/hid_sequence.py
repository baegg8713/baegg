"""UI-independent, testable HID sequence executor.

The device transport sends *absolute mouse* (5-byte) and keyboard (8-byte)
HOGP characteristic values. Report IDs are intentionally absent from values.
"""
from __future__ import annotations

from dataclasses import asdict, dataclass, field
import random
import struct
import threading
import time
from typing import Any, Callable


LETTER = {chr(i + 97): 4 + i for i in range(26)}
DIGIT = {str(i): (39 if i == 0 else 29 + i) for i in range(10)}
SPECIAL = {' ': 44, '\n': 40, '-': 45, '=': 46, '[': 47, ']': 48,
           '\\': 49, ';': 51, "'": 52, '`': 53, ',': 54, '.': 55, '/': 56}
SHIFTED = {'!': '1', '@': '2', '#': '3', '$': '4', '%': '5', '^': '6',
           '&': '7', '*': '8', '(': '9', ')': '0', '_': '-', '+': '=',
           '{': '[', '}': ']', '|': '\\', ':': ';', '"': "'", '~': '`',
           '<': ',', '>': '.', '?': '/'}
KEYS = {**LETTER, **DIGIT, **SPECIAL,
        'enter': 40, 'return': 40, 'esc': 41, 'escape': 41, 'backspace': 42,
        'tab': 43, 'space': 44, 'delete': 76, 'up': 82, 'down': 81,
        'left': 80, 'right': 79, 'home': 74, 'end': 77,
        'pageup': 75, 'pagedown': 78, 'f1': 58, 'f2': 59, 'f3': 60,
        'f4': 61, 'f5': 62, 'f6': 63, 'f7': 64, 'f8': 65, 'f9': 66,
        'f10': 67, 'f11': 68, 'f12': 69}
MODS = {'ctrl': 1, 'control': 1, 'shift': 2, 'alt': 4, 'win': 8, 'meta': 8}
BUTTONS = {1: 2, 2: 1, 3: 4, 'right': 2, 'left': 1, 'middle': 4}
KEY_PULSE_MS = 100
MOUSE_PULSE_MS = 120
RELEASE_GAP_MS = 35

# Korean 2-beolsik IME key strokes. Uppercase means Shift+key.
# The Windows IME must ALREADY be in Hangul mode; HID cannot query its state.
KO_JAMO = {
    'ㄱ':'r','ㄲ':'R','ㄴ':'s','ㄷ':'e','ㄸ':'E','ㄹ':'f','ㅁ':'a',
    'ㅂ':'q','ㅃ':'Q','ㅅ':'t','ㅆ':'T','ㅇ':'d','ㅈ':'w','ㅉ':'W',
    'ㅊ':'c','ㅋ':'z','ㅌ':'x','ㅍ':'v','ㅎ':'g',
    'ㅏ':'k','ㅐ':'o','ㅑ':'i','ㅒ':'O','ㅓ':'j','ㅔ':'p','ㅕ':'u',
    'ㅖ':'P','ㅗ':'h','ㅘ':'hk','ㅙ':'ho','ㅚ':'hl','ㅛ':'y','ㅜ':'n',
    'ㅝ':'nj','ㅞ':'np','ㅟ':'nl','ㅠ':'b','ㅡ':'m','ㅢ':'ml','ㅣ':'l',
    'ㄳ':'rt','ㄵ':'sw','ㄶ':'sg','ㄺ':'fr','ㄻ':'fa','ㄼ':'fq',
    'ㄽ':'ft','ㄾ':'fx','ㄿ':'fv','ㅀ':'fg','ㅄ':'qt',
}
CHO = 'ㄱㄲㄴㄷㄸㄹㅁㅂㅃㅅㅆㅇㅈㅉㅊㅋㅌㅍㅎ'
JUNG = ('ㅏ','ㅐ','ㅑ','ㅒ','ㅓ','ㅔ','ㅕ','ㅖ','ㅗ','ㅘ','ㅙ','ㅚ',
        'ㅛ','ㅜ','ㅝ','ㅞ','ㅟ','ㅠ','ㅡ','ㅢ','ㅣ')
JONG = ('','ㄱ','ㄲ','ㄳ','ㄴ','ㄵ','ㄶ','ㄷ','ㄹ','ㄺ','ㄻ','ㄼ',
        'ㄽ','ㄾ','ㄿ','ㅀ','ㅁ','ㅂ','ㅄ','ㅅ','ㅆ','ㅇ','ㅈ','ㅊ',
        'ㅋ','ㅌ','ㅍ','ㅎ')


@dataclass(frozen=True)
class Step:
    name: str
    argument: Any


@dataclass
class SequenceResult:
    status: str                      # completed | failed | cancelled | busy | cursor_unconfirmed
    steps_total: int
    steps_completed: int = 0
    elapsed_ms: float = 0.0
    seed: int = 0
    error: str | None = None
    failed_step: int | None = None    # 0-based index
    waits: list[dict[str, Any]] = field(default_factory=list)
    step_timings: list[dict[str, Any]] = field(default_factory=list)
    reports: list[dict[str, Any]] = field(default_factory=list)
    release_errors: list[str] = field(default_factory=list)
    io_cpu: int | None = None
    queue_ms: float | None = None
    completed_monotonic: float | None = None
    # 'completed' means reports accepted by the Pi/BlueZ notification path;
    # it is NOT a Windows/game click acknowledgement.

    @property
    def ok(self) -> bool:
        return self.status == 'completed'

    def to_dict(self) -> dict[str, Any]:
        return {**asdict(self), 'ok': self.ok}


def _plain_int(value: Any) -> bool:
    return type(value) is int


def _encode_ascii_char(ch: str) -> tuple[int, int]:
    if ch in LETTER:
        return 0, LETTER[ch]
    if ch in DIGIT or ch in SPECIAL:
        return 0, KEYS[ch]
    if ch in SHIFTED:
        return 2, KEYS[SHIFTED[ch]]
    if ch.isascii() and ch.isupper() and ch.lower() in LETTER:
        return 2, LETTER[ch.lower()]
    raise ValueError(f'Unsupported character {ch!r}; set layout="ko_2set" for Korean')


def _ko_strokes(ch: str) -> list[tuple[int, int]]:
    n = ord(ch) - 0xAC00
    if 0 <= n < 11172:
        jamo = (CHO[n // 588], JUNG[(n % 588) // 28], JONG[n % 28])
        keys = ''.join(KO_JAMO[j] for j in jamo if j)
    elif ch in KO_JAMO:
        keys = KO_JAMO[ch]
    elif ch.isascii() and (ch.isdigit() or ch in ' .,!?\n-'):
        return [_encode_ascii_char(ch)]
    else:
        raise ValueError(f'Unsupported Korean-layout character {ch!r}')
    return [_encode_ascii_char(k) for k in keys]


def _parse_combo(text: str) -> tuple[int, tuple[int, ...]]:
    pieces = [p.strip().lower() for p in text.split('+')]
    if not pieces or any(not p for p in pieces):
        raise ValueError('Empty key combination')
    mods = 0
    keys = []
    for piece in pieces:
        if piece in MODS:
            mods |= MODS[piece]
        elif piece in KEYS:
            usage = KEYS[piece]
            if usage not in keys:
                keys.append(usage)
        else:
            raise ValueError(f'Unknown key {piece!r}')
    if len(keys) > 6:
        raise ValueError('Maximum six non-modifier keys per keyboard report')
    return mods, tuple(keys)


def validate_sequence(sequence: Any, screen_width: int, screen_height: int,
                      require_wait: bool = True) -> list[Step]:
    """Validate the *entire* sequence before any HID input is emitted."""
    if not isinstance(sequence, list) or not sequence:
        raise ValueError('sequence must be a nonempty list of one-key dictionaries')
    if len(sequence) > 10000:
        raise ValueError('sequence exceeds 10000 steps')
    result = []
    last_was_action = False
    seen_goto = False
    for i, raw in enumerate(sequence):
        if not isinstance(raw, dict) or len(raw) != 1:
            raise ValueError(f'step {i}: exactly one command per dict is required')
        name, arg = next(iter(raw.items()))
        if name not in ('goto','wait','click','keyboard','keyboard_string',
                        'keydown','keyup','mousedown','mouseup','release'):
            raise ValueError(f'step {i}: unknown command {name!r}')
        if name == 'wait':
            if not _plain_int(arg) or not 1 <= arg <= 3600000:
                raise ValueError(f'step {i}: wait must be integer milliseconds 1..3600000')
            last_was_action = False
        else:
            if require_wait and last_was_action:
                raise ValueError(f'step {i}: explicit wait required between HID actions')
            last_was_action = True
        if name == 'goto':
            if not isinstance(arg, dict) or set(arg) != {'x','y'}:
                raise ValueError(f'step {i}: goto requires {{"x":int,"y":int}}')
            x,y=arg['x'],arg['y']
            if not (_plain_int(x) and _plain_int(y) and 0 <= x < screen_width and 0 <= y < screen_height):
                raise ValueError(f'step {i}: goto out of screen bounds')
            arg=(x,y)
            seen_goto=True
        elif name in ('click','mousedown','mouseup'):
            if (type(arg) not in (int,str)) or arg not in BUTTONS:
                raise ValueError(f'step {i}: button must be 1=right, 2=left, 3=middle')
            if not seen_goto:
                raise ValueError(f'step {i}: goto required before absolute mouse button input')
            arg=BUTTONS[arg]
        elif name in ('keyboard','keydown','keyup'):
            if not isinstance(arg,str):
                raise ValueError(f'step {i}: key combination must be string')
            arg=_parse_combo(arg)
        elif name == 'keyboard_string':
            if not isinstance(arg,dict) or not {'text','interval_ms'}.issubset(arg) or set(arg)-{'text','interval_ms','layout'}:
                raise ValueError(f'step {i}: keyboard_string needs text, interval_ms, optional layout')
            value=arg['text']; ms=arg['interval_ms']; layout=arg.get('layout','us')
            if not isinstance(value,str) or not value or len(value)>2000:
                raise ValueError(f'step {i}: keyboard_string text must be 1..2000 chars')
            if not _plain_int(ms) or not 1 <= ms <= 3600000:
                raise ValueError(f'step {i}: interval_ms must be positive integer milliseconds')
            if layout not in ('us','ko_2set'):
                raise ValueError(f'step {i}: layout must be us or ko_2set')
            compiled = []
            for ch in value:
                compiled.append([_encode_ascii_char(ch)] if layout=='us' else _ko_strokes(ch))
            arg=(compiled,ms,layout)
        elif name == 'release':
            if arg is not None:
                raise ValueError(f'step {i}: release value must be null')
        result.append(Step(name,arg))
    return result


class HidSequenceEngine:
    """A single-sequence executor, independent from BlueZ and any UI."""
    def __init__(self, screen_width: int, screen_height: int,
                 send_keyboard: Callable[[bytes], bool],
                 send_absolute_mouse: Callable[[bytes], bool],
                 *, key_pulse_ms: int = KEY_PULSE_MS, require_wait: bool = True,
                 sleeper: Callable[[float], None] | None = None):
        if not all(_plain_int(v) and 2 <= v <= 32768 for v in (screen_width,screen_height)):
            raise ValueError('screen size must be integer 2..32768')
        self.width, self.height = screen_width, screen_height
        self._send_kb = send_keyboard
        self._send_abs = send_absolute_mouse
        self._key_pulse = key_pulse_ms / 1000.0
        self._require_wait = require_wait
        self._cancel = threading.Event()
        self._mutex = threading.Lock()
        self._sleeper = sleeper
        self._reset_state()

    def _reset_state(self):
        self._modifiers = 0
        self._keys: list[int] = []
        self._kb_needs_release = False
        self._mouse_needs_release = False
        self._buttons = 0
        self._xy: tuple[int,int] | None = None

    def cancel(self) -> None:
        self._cancel.set()

    def _check_cancel(self) -> None:
        if self._cancel.is_set():
            raise InterruptedError('sequence cancelled')

    def _sleep(self, seconds: float) -> None:
        self._check_cancel()
        if self._sleeper is not None:
            self._sleeper(seconds)
        else:
            if self._cancel.wait(seconds):
                raise InterruptedError('sequence cancelled')
        self._check_cancel()

    def _kb_report(self, extra_mods: int=0, extra_keys=()) -> bytes:
        keys=list(self._keys)
        for key in extra_keys:
            if key not in keys:
                keys.append(key)
        if len(keys)>6:
            raise ValueError('too many keys')
        return bytes([self._modifiers|extra_mods,0,*keys,*([0]*(6-len(keys)))])

    def _post(self, channel, report, pressed, send):
        start = time.monotonic()
        accepted = False
        try:
            accepted = bool(send(report))
            if not accepted:
                raise ConnectionError(f'{channel} HID report not subscribed in active protocol')
        finally:
            self._result.reports.append({
                'step': self._result.failed_step, 'channel': channel, 'pressed': pressed,
                'start_ms': round((start - self._started) * 1000, 3),
                'end_ms': round((time.monotonic() - self._started) * 1000, 3),
                'accepted': accepted,
            })

    def _post_kb(self, report: bytes) -> None:
        pressed = any(report)
        self._kb_needs_release |= pressed
        self._post('keyboard', report, pressed, self._send_kb)
        self._kb_needs_release = pressed

    def _post_abs(self, report: bytes) -> None:
        pressed = bool(report[0])
        self._mouse_needs_release |= pressed
        self._post('absolute mouse', report, pressed, self._send_abs)
        self._mouse_needs_release = pressed

    def _abs_report(self, button: int | None=None) -> bytes:
        if self._xy is None:
            raise ValueError('goto is required before absolute mouse button input')
        x,y=self._xy
        ax=round(x*32767/(self.width-1))
        ay=round(y*32767/(self.height-1))
        return struct.pack('<BHH', self._buttons if button is None else button,ax,ay)

    def _goto(self, x: int, y: int) -> None:
        self._xy=(x,y)
        self._post_abs(self._abs_report())

    def _click(self, button: int) -> None:
        self._post_abs(self._abs_report(self._buttons|button))
        self._sleep(MOUSE_PULSE_MS / 1000)
        self._post_abs(self._abs_report(self._buttons))
        self._sleep(RELEASE_GAP_MS / 1000)

    def _keyboard(self, combo) -> None:
        mods, keys=combo
        self._post_kb(self._kb_report(mods,keys))
        self._sleep(self._key_pulse)
        self._post_kb(self._kb_report())
        self._sleep(RELEASE_GAP_MS / 1000)

    def _keydown(self, combo) -> None:
        mods,keys=combo
        self._modifiers|=mods
        for k in keys:
            if k not in self._keys:
                self._keys.append(k)
        self._post_kb(self._kb_report())

    def _keyup(self, combo) -> None:
        mods,keys=combo
        self._modifiers&=~mods
        self._keys=[key for key in self._keys if key not in keys]
        self._post_kb(self._kb_report())

    def _mousedown(self, button: int) -> None:
        self._buttons|=button
        self._post_abs(self._abs_report())

    def _mouseup(self, button: int) -> None:
        self._buttons&=~button
        self._post_abs(self._abs_report())

    def _keyboard_string(self, arg, rng: random.Random | None, waits, i: int):
        compiled, interval_ms, _layout=arg
        if self._modifiers or self._keys:
            raise ValueError('keyboard_string cannot run while keyboard keys are held')
        for ci, strokes in enumerate(compiled):
            for combo in strokes:
                self._keyboard((combo[0],(combo[1],)))
            if ci < len(compiled)-1:
                self._timed_wait(interval_ms,rng,waits,i,ci)

    def _timed_wait(self, base_ms: int, rng: random.Random | None, waits: list,
                     step_index: int, char_index: int | None = None):
        u=rng.uniform(0.1,1.0) if rng is not None else 0
        actual_ms=base_ms + base_ms/10.0*u
        waits.append({'step':step_index,'char':char_index,'base_ms':base_ms,
                      'random_factor':u,'actual_ms':actual_ms})
        self._sleep(actual_ms/1000)

    def _release_all(self):
        self._modifiers=0;self._keys=[];self._buttons=0
        errors = []
        if self._kb_needs_release:
            try:
                self._post_kb(bytes(8))
            except Exception as error:
                errors.append(str(error))
        if self._mouse_needs_release:
            try:
                self._post_abs(self._abs_report(0))
            except Exception as error:
                errors.append(str(error))
        return errors

    def run(self, sequence: list[dict], *, seed: int | None = None, jitter: bool = True,
            cancel_event: threading.Event | None = None) -> SequenceResult:
        started=time.monotonic()
        seed=(time.time_ns() if seed is None else seed) if jitter else None
        if not self._mutex.acquire(blocking=False):
            return SequenceResult('busy',len(sequence) if isinstance(sequence,list) else 0,
                                  elapsed_ms=(time.monotonic()-started)*1000,seed=seed,
                                  error='another sequence is running')
        result=SequenceResult('failed',len(sequence) if isinstance(sequence,list) else 0,
                              seed=seed)
        self._cancel = cancel_event if cancel_event is not None else threading.Event()
        self._result = result
        self._started = started
        self._reset_state()
        try:
            plan=validate_sequence(sequence,self.width,self.height,self._require_wait)
            rng=random.Random(seed) if jitter else None
            for index,step in enumerate(plan):
                self._check_cancel()
                result.failed_step=index
                step_started = time.monotonic() if not jitter else None
                if step.name=='goto':self._goto(*step.argument)
                elif step.name=='click':self._click(step.argument)
                elif step.name=='keyboard':self._keyboard(step.argument)
                elif step.name=='keyboard_string':self._keyboard_string(step.argument,rng,result.waits,index)
                elif step.name=='keydown':self._keydown(step.argument)
                elif step.name=='keyup':self._keyup(step.argument)
                elif step.name=='mousedown':self._mousedown(step.argument)
                elif step.name=='mouseup':self._mouseup(step.argument)
                elif step.name=='release':
                    errors = self._release_all()
                    if errors:
                        result.release_errors.extend(errors)
                        raise ConnectionError('; '.join(errors))
                elif step.name=='wait':self._timed_wait(step.argument,rng,result.waits,index)
                result.steps_completed+=1
                if step_started is not None:
                    result.step_timings.append({
                        'step': index, 'command': step.name,
                        'start_ms': round((step_started - started)*1000, 3),
                        'end_ms': round((time.monotonic() - started)*1000, 3),
                    })
            result.status='completed'
            result.failed_step=None
        except InterruptedError as e:
            result.status='cancelled';result.error=str(e)
        except Exception as e:
            result.status='failed';result.error=f'{type(e).__name__}: {e}'
        finally:
            errors = self._release_all()
            result.release_errors.extend(errors)
            if errors and result.ok:
                result.status = 'failed'
                result.error = '; '.join(errors)
            self._reset_state()
            result.elapsed_ms=round((time.monotonic()-started)*1000,3)
            self._mutex.release()
        return result
