"""UI 와 무관하고 테스트할 수 있는 HID 시퀀스 검증기·실행기입니다.

계층: 순수 계산(검증·인코딩) + HID(실행 엔진). 장치 전송 함수는 주입받으므로 BlueZ·UI 를 모른다.
장치 전송 계층은 *절대 좌표 마우스*(5바이트)와 키보드(8바이트) HOGP 특성 값을 보낸다.
값에 Report ID 는 일부러 넣지 않는다(HOGP 는 Report ID 를 특성의 Report Reference 로 구분한다).

누가 부르는가:
- validate_sequence: pi_app/native_hid.py(C++ 실행기로 보내기 전 검증·컴파일), pi_app/sequence_editor.py,
  pi_app/battle_inputs.py, pi_app/hunting.py, pi_app/decision.py 등 시퀀스를 만드는 모든 곳.
- HidSequenceEngine: 옛 파이썬 BLE 구현 ble_hid_io.py 와 tests/test_hid_sequence.py.
  통합 앱의 실제 실행은 같은 규칙을 C++ 로 옮긴 native/hid_worker.cpp 가 한다.
- SequenceResult: 두 실행기의 공통 결과 형식(native_hid.py 가 C++ 결과 JSON 을 이 타입으로 바꾼다).
"""
from __future__ import annotations

from dataclasses import asdict, dataclass, field
import random
import struct
import threading
import time
from typing import Any, Callable


# USB HID Keyboard/Keypad 페이지(0x07)의 usage ID 표입니다.
# HID 보고에는 문자가 아니라 키 위치 번호가 실리므로 문자·키 이름을 이 번호로 바꿔야 한다.
# LETTER: a..z → 4..29. DIGIT: 1..9 → 30..38, 0 → 39(키보드 배열에서 0 이 9 뒤에 있다).
# SPECIAL: Shift 없이 나오는 기호(US 배열). 51(';') 다음 50 은 비US 키라 쓰지 않는다.
LETTER = {chr(i + 97): 4 + i for i in range(26)}
DIGIT = {str(i): (39 if i == 0 else 29 + i) for i in range(10)}
SPECIAL = {' ': 44, '\n': 40, '-': 45, '=': 46, '[': 47, ']': 48,
           '\\': 49, ';': 51, "'": 52, '`': 53, ',': 54, '.': 55, '/': 56}
# SHIFTED 는 Shift 와 함께 눌러야 나오는 기호 → 같은 자리의 기본 문자입니다(US 배열).
# 기호마다 usage 를 따로 두지 않고 기본 문자의 usage + Shift 수정키로 만든다.
SHIFTED = {'!': '1', '@': '2', '#': '3', '$': '4', '%': '5', '^': '6',
           '&': '7', '*': '8', '(': '9', ')': '0', '_': '-', '+': '=',
           '{': '[', '}': ']', '|': '\\', ':': ';', '"': "'", '~': '`',
           '<': ',', '>': '.', '?': '/'}
# KEYS 는 시퀀스의 키 이름(소문자) → usage ID 입니다(문자 + 이름 붙은 특수 키).
# 같은 키를 부르는 별칭(enter/return, esc/escape)을 함께 둬 시퀀스 작성 실수를 줄인다.
# 화살표: right 79, left 80, down 81, up 82. F1..F12: 58..69.
KEYS = {**LETTER, **DIGIT, **SPECIAL,
        'enter': 40, 'return': 40, 'esc': 41, 'escape': 41, 'backspace': 42,
        'tab': 43, 'space': 44, 'delete': 76, 'up': 82, 'down': 81,
        'left': 80, 'right': 79, 'home': 74, 'end': 77,
        'pageup': 75, 'pagedown': 78, 'f1': 58, 'f2': 59, 'f3': 60,
        'f4': 61, 'f5': 62, 'f6': 63, 'f7': 64, 'f8': 65, 'f9': 66,
        'f10': 67, 'f11': 68, 'f12': 69}
# MODS 는 수정키 이름 → 키보드 보고 첫 바이트의 비트입니다(왼쪽 Ctrl=1, Shift=2, Alt=4, GUI=8).
# 수정키는 6개 키 슬롯이 아니라 이 비트 필드로만 보내야 호스트가 조합키로 인식한다.
MODS = {'ctrl': 1, 'control': 1, 'shift': 2, 'alt': 4, 'win': 8, 'meta': 8}
# BUTTONS 는 시퀀스의 버튼 번호·이름 → 마우스 보고 버튼 비트(HID: bit0 왼쪽, bit1 오른쪽, bit2 가운데)입니다.
# 시퀀스 번호는 이 앱의 약속(1=오른쪽, 2=왼쪽, 3=가운데)이고 HID 비트 순서와 다르므로 여기서만 바꾼다.
BUTTONS = {1: 2, 2: 1, 3: 4, 'right': 2, 'left': 1, 'middle': 4}
# 키·버튼을 눌렀다 떼는 기본 시간(ms)과, 뗀 뒤 다음 동작 전까지 쉬는 시간(ms)입니다.
# 누름이 너무 짧으면 호스트(게임)가 입력을 놓칠 수 있어 고정 유지 시간을 둔 것으로 보인다.
# KEY_PULSE_MS 는 엔진 생성 인자로 바꿀 수 있고, MOUSE_PULSE_MS·RELEASE_GAP_MS 는 고정이다.
KEY_PULSE_MS = 100
MOUSE_PULSE_MS = 120
RELEASE_GAP_MS = 35

# 한국어 두벌식 IME 키 입력 표. 대문자는 Shift+키 를 뜻한다.
# Windows IME 가 *이미* 한글 모드여야 한다. HID 로는 IME 상태를 물을 수 없다.
# 겹모음·겹받침은 구성 자모의 키를 차례로 누른다(예: ㅘ = h,k).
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
# 유니코드 한글 음절 분해용 초성(19)·중성(21)·종성(28, 첫 칸은 받침 없음) 순서표입니다.
# 순서가 유니코드 표준 배치와 같아야 (음절-0xAC00) 의 몫·나머지로 자모를 찾을 수 있다.
CHO = 'ㄱㄲㄴㄷㄸㄹㅁㅂㅃㅅㅆㅇㅈㅉㅊㅋㅌㅍㅎ'
JUNG = ('ㅏ','ㅐ','ㅑ','ㅒ','ㅓ','ㅔ','ㅕ','ㅖ','ㅗ','ㅘ','ㅙ','ㅚ',
        'ㅛ','ㅜ','ㅝ','ㅞ','ㅟ','ㅠ','ㅡ','ㅢ','ㅣ')
JONG = ('','ㄱ','ㄲ','ㄳ','ㄴ','ㄵ','ㄶ','ㄷ','ㄹ','ㄺ','ㄻ','ㄼ',
        'ㄽ','ㄾ','ㄿ','ㅀ','ㅁ','ㅂ','ㅄ','ㅅ','ㅆ','ㅇ','ㅈ','ㅊ',
        'ㅋ','ㅌ','ㅍ','ㅎ')


@dataclass(frozen=True)
class Step:
    """Step 은 검증을 통과한 시퀀스 한 단계(명령 이름 + 실행용으로 변환한 인자)입니다.

    원본 사전 대신 변환된 인자(좌표 튜플, usage 코드, 버튼 비트)를 담아, 실행 중에는 다시 검사하지 않게 한다.
    """
    name: str
    argument: Any


@dataclass
class SequenceResult:
    """SequenceResult 는 시퀀스 실행 한 번의 결과와 진단 기록입니다.

    파이썬 엔진과 C++ 실행기가 같은 필드로 결과를 내므로 UI·로그가 실행기를 구분하지 않아도 된다.
    시간 필드(_ms)는 시퀀스 시작부터의 밀리초다. 'completed' 는 Pi/BlueZ 가 보고를 받아들였다는 뜻일 뿐이다.
    """
    status: str                      # completed | failed | cancelled | busy | cursor_unconfirmed
    steps_total: int
    steps_completed: int = 0
    elapsed_ms: float = 0.0
    seed: int = 0
    error: str | None = None
    failed_step: int | None = None    # 0부터 센 단계 번호
    waits: list[dict[str, Any]] = field(default_factory=list)
    step_timings: list[dict[str, Any]] = field(default_factory=list)
    reports: list[dict[str, Any]] = field(default_factory=list)
    release_errors: list[str] = field(default_factory=list)
    io_cpu: int | None = None
    queue_ms: float | None = None
    completed_monotonic: float | None = None
    # 'completed' 는 Pi/BlueZ notification 경로가 보고를 받아들였다는 뜻이다.
    # Windows·게임이 클릭을 처리했다는 확인이 *아니다*.

    @property
    def ok(self) -> bool:
        """ok 는 status 가 'completed' 인지를 돌려줍니다.

        busy·cancelled·cursor_unconfirmed 도 실패로 다뤄야 하므로 문자열 비교를 한 곳에 모았다.
        """
        return self.status == 'completed'

    def to_dict(self) -> dict[str, Any]:
        """to_dict 는 모든 필드와 ok 를 담은 사전을 돌려줍니다.

        ok 는 property 라 asdict 에 빠지므로, 로그·JSON 으로 낼 때 함께 넣는다.
        """
        return {**asdict(self), 'ok': self.ok}


def _plain_int(value: Any) -> bool:
    """_plain_int 는 값이 bool 이 아닌 순수 int 인지 돌려줍니다.

    bool 은 int 의 하위 클래스라 isinstance 로는 True 가 좌표·밀리초로 통과하므로 type 으로 정확히 비교한다.
    """
    return type(value) is int


def _encode_ascii_char(ch: str) -> tuple[int, int]:
    """_encode_ascii_char 는 US 배열 문자 하나를 (수정키 비트, usage ID) 로 바꿉니다.

    Shift 가 필요한 기호·대문자는 수정키 2(Shift)로 표현해 한 번의 키 누름으로 보낸다.
    지원하지 않는 문자(한글 등)는 ValueError 로, ko_2set 배열을 쓰라고 알린다.
    """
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
    """_ko_strokes 는 한글 음절·자모 하나를 두벌식 키 입력 목록 [(수정키, usage), ...] 으로 바꿉니다.

    HID 는 문자를 보낼 수 없어 IME 가 조합하도록 자모 키를 차례로 눌러야 한다.
    음절은 유니코드 공식: n = 음절-0xAC00(0..11171), 초성 n//588, 중성 (n%588)//28, 종성 n%28.
    숫자와 일부 기호(' .,!?\\n-')는 한글 모드에서도 그대로 나오므로 US 인코딩을 쓴다.
    """
    n = ord(ch) - 0xAC00
    if 0 <= n < 11172:
        jamo = (CHO[n // 588], JUNG[(n % 588) // 28], JONG[n % 28])
        # 받침 없음('')은 건너뛴다.
        keys = ''.join(KO_JAMO[j] for j in jamo if j)
    elif ch in KO_JAMO:
        keys = KO_JAMO[ch]
    elif ch.isascii() and (ch.isdigit() or ch in ' .,!?\n-'):
        return [_encode_ascii_char(ch)]
    else:
        raise ValueError(f'Unsupported Korean-layout character {ch!r}')
    return [_encode_ascii_char(k) for k in keys]


def _parse_combo(text: str) -> tuple[int, tuple[int, ...]]:
    """_parse_combo 는 'ctrl+shift+a' 같은 조합 문자열을 (수정키 비트 합, 일반 키 usage 튜플) 로 바꿉니다.

    키보드 보고는 수정키 비트 1바이트 + 일반 키 6칸이라, 이 형식으로 나눠야 보고를 만들 수 있다.
    일반 키가 6개를 넘으면 한 보고에 담을 수 없어 ValueError. 같은 키 중복은 한 번만 넣는다.
    """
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
    """validate_sequence 는 HID 입력을 하나라도 보내기 전에 시퀀스 *전체*를 검증하고 Step 목록으로 바꿉니다.

    중간 단계에서 오류가 나면 앞 단계 입력만 반쯤 실행된 채 멈추므로, 실행 전에 모두 검사한다.
    형식: [{명령: 인자}, ...], 단계 최대 10000개. 좌표는 0 ≤ x < screen_width 의 화면 픽셀.
    require_wait 이면 wait 가 아닌 동작 두 개가 연달아 올 수 없다(동작 사이 대기 시간을 사람이 정하게 한다).
    마우스 버튼은 앞에 goto 가 있어야 한다(절대 좌표 보고에 좌표가 필요하다). 오류는 ValueError.
    """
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
        # wait 는 1ms..1시간. wait 를 뺀 모든 명령(release 포함)은 "동작"으로 센다.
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
            # type 검사를 먼저 해 bool·float(1.0) 이 BUTTONS 키로 통과하지 않게 한다.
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
            # text·interval_ms 는 필수, layout 만 선택이고 그 밖의 키는 거절한다(오타가 조용히 무시되지 않게).
            if not isinstance(arg,dict) or not {'text','interval_ms'}.issubset(arg) or set(arg)-{'text','interval_ms','layout'}:
                raise ValueError(f'step {i}: keyboard_string needs text, interval_ms, optional layout')
            value=arg['text']; ms=arg['interval_ms']; layout=arg.get('layout','us')
            if not isinstance(value,str) or not value or len(value)>2000:
                raise ValueError(f'step {i}: keyboard_string text must be 1..2000 chars')
            if not _plain_int(ms) or not 1 <= ms <= 3600000:
                raise ValueError(f'step {i}: interval_ms must be positive integer milliseconds')
            if layout not in ('us','ko_2set'):
                raise ValueError(f'step {i}: layout must be us or ko_2set')
            # 글자마다 키 입력 목록을 미리 만들어 둬, 지원하지 않는 글자를 실행 전에 잡는다.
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
    """HidSequenceEngine 은 시퀀스 하나를 실행하는 엔진으로, BlueZ·UI 와 독립적입니다.

    전송 함수(bytes → bool)와 sleeper 를 주입받아 실제 장치 없이 테스트할 수 있게 한다.
    한 번에 한 시퀀스만 실행하며(_mutex), 끝나거나 실패·취소되면 눌린 키·버튼을 반드시 뗀다.
    run 을 부른 스레드에서 블록하며 실행한다. cancel 은 다른 스레드에서 불러도 된다.
    """
    def __init__(self, screen_width: int, screen_height: int,
                 send_keyboard: Callable[[bytes], bool],
                 send_absolute_mouse: Callable[[bytes], bool],
                 *, key_pulse_ms: int = KEY_PULSE_MS, require_wait: bool = True,
                 sleeper: Callable[[float], None] | None = None):
        """__init__ 은 화면 크기·전송 함수·대기 방식을 받아 엔진을 만듭니다.

        화면 크기는 절대 좌표 변환의 분모(크기-1)가 되므로 2..32768 정수만 받는다.
        sleeper 를 주면 실제로 기다리지 않고 그 함수를 부른다(테스트용). 없으면 취소 이벤트로 기다린다.
        """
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
        """_reset_state 는 눌린 키·버튼·커서 위치 상태를 비웁니다.

        이전 시퀀스의 상태가 다음 시퀀스 보고에 섞이지 않게 run 시작과 끝에서 부른다.
        _xy 가 None 이면 아직 goto 가 없어 마우스 보고를 만들 수 없다는 뜻이다.
        """
        self._modifiers = 0
        self._keys: list[int] = []
        self._kb_needs_release = False
        self._mouse_needs_release = False
        self._buttons = 0
        self._xy: tuple[int,int] | None = None

    def cancel(self) -> None:
        """cancel 은 현재 실행 중인 시퀀스에 취소를 알립니다.

        run 이 시작할 때마다 취소 이벤트를 새로(또는 cancel_event 로) 바꿔 끼우므로,
        실행 중에 불러야 효과가 있고 run 전에 부른 cancel 은 다음 run 에 이어지지 않는다.
        """
        self._cancel.set()

    def _check_cancel(self) -> None:
        """_check_cancel 은 취소됐으면 InterruptedError 를 냅니다.

        run 이 InterruptedError 를 'cancelled' 상태로 바꾸므로 취소를 예외로 흘려보낸다.
        """
        if self._cancel.is_set():
            raise InterruptedError('sequence cancelled')

    def _sleep(self, seconds: float) -> None:
        """_sleep 은 seconds 초 기다리되 취소되면 바로 InterruptedError 를 냅니다.

        time.sleep 대신 Event.wait 를 써야 긴 wait 중에도 취소가 즉시 반영된다.
        sleeper 가 주입되면(테스트) 실제로 기다리지 않고 그 함수에 시간을 넘긴다.
        """
        self._check_cancel()
        if self._sleeper is not None:
            self._sleeper(seconds)
        else:
            if self._cancel.wait(seconds):
                raise InterruptedError('sequence cancelled')
        self._check_cancel()

    def _kb_report(self, extra_mods: int=0, extra_keys=()) -> bytes:
        """_kb_report 는 현재 눌린 상태에 extra 를 더한 8바이트 키보드 보고를 만듭니다.

        keydown 으로 잡고 있는 키를 유지한 채 다른 키를 짧게 누를 수 있도록 상태와 합친다.
        형식: [수정키 비트, 예약 0, 키1..키6(빈칸 0)]. 일반 키가 6개를 넘으면 ValueError.
        """
        keys=list(self._keys)
        for key in extra_keys:
            if key not in keys:
                keys.append(key)
        if len(keys)>6:
            raise ValueError('too many keys')
        return bytes([self._modifiers|extra_mods,0,*keys,*([0]*(6-len(keys)))])

    def _post(self, channel, report, pressed, send):
        """_post 는 보고 하나를 보내고 그 시각·수락 여부를 result.reports 에 남깁니다.

        send 가 False(호스트가 구독하지 않음)면 입력이 사라진 것이라 ConnectionError 로 시퀀스를 멈춘다.
        실패해도 기록은 남기도록 finally 에서 적는다. 'step' 은 현재 실행 중인 단계 번호다
        (run 이 failed_step 을 현재 단계로 갱신해 두므로 그 값을 쓴다).
        """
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
        """_post_kb 는 키보드 보고를 보내고 "떼기 필요" 여부를 갱신합니다.

        누름 보고는 전송 전에 표시해 둔다: 전송이 시간 초과로 실패해도 실제로 닿았을 수 있어
        마지막 해제(_release_all)가 반드시 떼기 보고를 보내게 하려는 것이다.
        전송이 성공하면 이번 보고가 누름인지로 덮어쓴다.
        """
        pressed = any(report)
        self._kb_needs_release |= pressed
        self._post('keyboard', report, pressed, self._send_kb)
        self._kb_needs_release = pressed

    def _post_abs(self, report: bytes) -> None:
        """_post_abs 는 절대 마우스 보고를 보내고 "버튼 떼기 필요" 여부를 갱신합니다.

        첫 바이트(버튼 비트)만 누름으로 본다. 좌표만 바뀐 보고는 떼기 대상이 아니다.
        표시 순서의 이유는 _post_kb 와 같다.
        """
        pressed = bool(report[0])
        self._mouse_needs_release |= pressed
        self._post('absolute mouse', report, pressed, self._send_abs)
        self._mouse_needs_release = pressed

    def _abs_report(self, button: int | None=None) -> bytes:
        """_abs_report 는 현재 커서 위치로 5바이트 절대 마우스 보고를 만듭니다.

        화면 픽셀 0..크기-1 을 Report Map 의 논리 범위 0..32767 로 늘려야 Windows 가 같은 픽셀로 되돌린다.
        형식: '<BHH' = 버튼 비트(1바이트) + X·Y(리틀엔디언 uint16). button 이 None 이면 현재 눌린 버튼을 쓴다.
        goto 전이면 좌표가 없어 ValueError.
        """
        if self._xy is None:
            raise ValueError('goto is required before absolute mouse button input')
        x,y=self._xy
        ax=round(x*32767/(self.width-1))
        ay=round(y*32767/(self.height-1))
        return struct.pack('<BHH', self._buttons if button is None else button,ax,ay)

    def _goto(self, x: int, y: int) -> None:
        """_goto 는 커서를 화면 픽셀 (x, y) 로 옮기는 보고를 보냅니다.

        눌린 버튼은 유지한 채 좌표만 바꾸므로 mousedown → goto → mouseup 으로 끌기를 할 수 있다.
        """
        self._xy=(x,y)
        self._post_abs(self._abs_report())

    def _click(self, button: int) -> None:
        """_click 은 현재 위치에서 버튼을 MOUSE_PULSE_MS 동안 눌렀다 뗍니다.

        뗀 뒤 RELEASE_GAP_MS 를 쉬어 다음 입력이 같은 클릭으로 합쳐지지 않게 한다.
        이미 mousedown 으로 잡은 버튼은 유지한다.
        """
        self._post_abs(self._abs_report(self._buttons|button))
        self._sleep(MOUSE_PULSE_MS / 1000)
        self._post_abs(self._abs_report(self._buttons))
        self._sleep(RELEASE_GAP_MS / 1000)

    def _keyboard(self, combo) -> None:
        """_keyboard 는 조합키를 key_pulse 동안 눌렀다 뗍니다.

        keydown 으로 잡은 키는 유지한 채 조합만 더했다 빼고, 뗀 뒤 RELEASE_GAP_MS 를 쉰다.
        combo 는 _parse_combo 결과 (수정키 비트, usage 튜플)이다.
        """
        mods, keys=combo
        self._post_kb(self._kb_report(mods,keys))
        self._sleep(self._key_pulse)
        self._post_kb(self._kb_report())
        self._sleep(RELEASE_GAP_MS / 1000)

    def _keydown(self, combo) -> None:
        """_keydown 은 조합키를 누른 상태로 상태에 더하고 보고를 보냅니다.

        유지 시간을 시퀀스의 wait 로 정하려고(keydown → wait → keyup) 누름과 뗌을 나눠 둔다.
        """
        mods,keys=combo
        self._modifiers|=mods
        for k in keys:
            if k not in self._keys:
                self._keys.append(k)
        self._post_kb(self._kb_report())

    def _keyup(self, combo) -> None:
        """_keyup 은 조합키를 상태에서 빼고 보고를 보냅니다.

        나머지 잡고 있는 키는 그대로 둔다.
        """
        mods,keys=combo
        self._modifiers&=~mods
        self._keys=[key for key in self._keys if key not in keys]
        self._post_kb(self._kb_report())

    def _mousedown(self, button: int) -> None:
        """_mousedown 은 버튼을 눌린 상태로 더하고 현재 위치로 보고합니다.

        끌기처럼 누른 채 이동해야 하는 입력을 위해 누름과 뗌을 나눠 둔다.
        """
        self._buttons|=button
        self._post_abs(self._abs_report())

    def _mouseup(self, button: int) -> None:
        """_mouseup 은 버튼을 상태에서 빼고 현재 위치로 보고합니다.

        다른 눌린 버튼은 그대로 둔다.
        """
        self._buttons&=~button
        self._post_abs(self._abs_report())

    def _keyboard_string(self, arg, rng: random.Random | None, waits, i: int):
        """_keyboard_string 은 미리 인코딩한 글자들을 글자마다 키 입력으로 치고 사이에 간격을 둡니다.

        잡고 있는 키가 있으면 수정키가 섞여 다른 글자가 나오므로 ValueError 로 거절한다.
        한 글자(한글 음절)의 자모 키들 사이에는 간격 없이 _keyboard 의 고정 누름·떼기 시간만 쓰고,
        글자 사이에만 interval_ms(+jitter)를 기다린다. 마지막 글자 뒤에는 기다리지 않는다.
        """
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
        """_timed_wait 는 base_ms 에 무작위 가산을 더한 시간만큼 기다리고 기록합니다.

        사람 입력처럼 매번 간격이 조금씩 다르게 하려는 것으로 보인다. 가산은 base 의 1~10%
        (u∈[0.1,1.0], 실제 = base + base/10·u)이고 늘리기만 해 요청한 최소 대기는 지킨다.
        rng 가 None(jitter 꺼짐, 전투·측정용)이면 정확히 base_ms 를 기다린다.
        """
        u=rng.uniform(0.1,1.0) if rng is not None else 0
        actual_ms=base_ms + base_ms/10.0*u
        waits.append({'step':step_index,'char':char_index,'base_ms':base_ms,
                      'random_factor':u,'actual_ms':actual_ms})
        self._sleep(actual_ms/1000)

    def _release_all(self):
        """_release_all 은 눌린 키·버튼 상태를 비우고, 필요한 채널에만 떼기 보고를 보냅니다.

        키가 눌린 채 남으면 호스트에서 계속 입력되므로 실패·취소 뒤에도 반드시 부른다.
        한 채널의 전송 실패가 다른 채널의 떼기를 막지 않도록 오류를 모아 문자열 목록으로 돌려준다.
        마우스는 좌표를 유지한 채 버튼만 0 으로 보낸다(좌표 0 을 보내면 커서가 튄다).
        """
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
        """run 은 시퀀스를 검증한 뒤 단계별로 실행하고 SequenceResult 를 돌려줍니다(예외를 내지 않는다).

        오류·취소는 결과 status 로 바꾸고, 어떤 경우든 finally 에서 눌린 입력을 떼어 호스트에 키가 남지 않게 한다.
        이미 다른 run 이 실행 중이면 기다리지 않고 'busy' 를 돌려준다.
        jitter=True 면 seed(없으면 현재 ns)로 대기 가산을 재현 가능하게 만들고, False 면 seed=None 이며
        단계별 시작·끝 시각(step_timings)을 기록한다. cancel_event 를 주면 그것으로 취소를 받는다.
        """
        started=time.monotonic()
        seed=(time.time_ns() if seed is None else seed) if jitter else None
        if not self._mutex.acquire(blocking=False):
            return SequenceResult('busy',len(sequence) if isinstance(sequence,list) else 0,
                                  elapsed_ms=(time.monotonic()-started)*1000,seed=seed,
                                  error='another sequence is running')
        result=SequenceResult('failed',len(sequence) if isinstance(sequence,list) else 0,
                              seed=seed)
        # 아래 세 값은 _post 가 기록에 쓰는 실행 단위 상태다. _mutex 를 잡은 동안만 유효하다.
        self._cancel = cancel_event if cancel_event is not None else threading.Event()
        self._result = result
        self._started = started
        self._reset_state()
        try:
            plan=validate_sequence(sequence,self.width,self.height,self._require_wait)
            rng=random.Random(seed) if jitter else None
            for index,step in enumerate(plan):
                self._check_cancel()
                # failed_step 은 "지금 실행 중인 단계"를 뜻하다가, 성공하면 끝에서 None 으로 지운다.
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
                    # 명시적 release 단계의 떼기 실패는 입력이 남았을 수 있으므로 시퀀스를 실패로 끝낸다.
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
            # 성공·실패·취소 모두 마지막에 떼기를 시도한다. 성공했는데 떼기가 실패하면 실패로 바꾼다
            # (호스트에 입력이 눌린 채 남았을 수 있으므로).
            errors = self._release_all()
            result.release_errors.extend(errors)
            if errors and result.ok:
                result.status = 'failed'
                result.error = '; '.join(errors)
            self._reset_state()
            result.elapsed_ms=round((time.monotonic()-started)*1000,3)
            self._mutex.release()
        return result
