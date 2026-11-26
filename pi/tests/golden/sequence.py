"""sequence.py 는 Python validate_sequence 의 결과를 골든 데이터로 저장합니다.

C++ common::validate_sequence 가 Python 판과 같은 규칙·같은 오류 문장을 내는지 비교하려고 존재한다.
무작위(고정 seed)로 유효·무효 시퀀스 수천 개를 만들고, 각각의 컴파일 결과 또는 오류 문장을
tests/data/sequence/cases.json 에 쓴다. 실행: cd pi/legacy && PYTHONPATH=/tmp/shim python3 ../tests/golden/sequence.py

컴파일 결과 형식(C++ 테스트가 같은 형식으로 바꿔 비교한다):
  [이름, 인자] 목록. goto=[x,y], wait=ms, 버튼=HID 비트, keyboard·keydown·keyup=[mods,[usage...]],
  keyboard_string=[[[[mods,usage],...] 글자마다], interval_ms, layout], release=null.
"""
import json
import random
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / 'legacy'))

from hid_sequence import KEYS, KO_JAMO, MODS, validate_sequence  # noqa: E402

OUT = HERE.parent / 'data' / 'sequence' / 'cases.json'

# 무작위 문자열에 쓰는 글자 모음이다. C++ 가 흉내 내는 Python str 동작(repr·strip·lower)의 범위 안에서 고른다.
ASCII = [chr(c) for c in range(32, 127)]
CONTROL = ['\n', '\t', '\r', '\x01', '\x7f', '\x1f']
KOREAN = list('한글가나다라마바사아자차카타파하뷁쀍됐') + list(KO_JAMO)
OTHER = ['é', 'Ä', 'Ω', 'ж', 'Ж', 'K', '　', '\xa0', '​', ' ', '\xad', '€', '😀', 'ß', 'ÿ']
POOL = ASCII * 3 + CONTROL + KOREAN * 2 + OTHER
NAMES = ['goto', 'wait', 'click', 'keyboard', 'keyboard_string', 'keydown', 'keyup', 'mousedown', 'mouseup', 'release']
KEY_NAMES = sorted(KEYS) + sorted(MODS)


def rand_text(rng, low=1, high=8, pool=POOL):
    return ''.join(rng.choice(pool) for _ in range(rng.randint(low, high)))


def rand_int(rng):
    return rng.choice([0, 1, -1, 2, 3, 4, 5, 100, 1919, 1920, 1079, 1080, 3600000, 3600001,
                       rng.randint(-5, 5000), rng.randint(1, 3600000), 2 ** 31, 2 ** 63 - 1, 2 ** 64 + 5])


def rand_bad_value(rng):
    return rng.choice([None, True, False, 1.0, 2.5, 'x', '1', [], [1, 2], {}, {'x': 1}, -1, 0, rand_text(rng)])


def rand_combo(rng, valid=True):
    if valid:
        parts = rng.sample(KEY_NAMES, rng.randint(1, 4))
        parts = [p.upper() if rng.random() < .2 else p for p in parts]
        parts = [(' ' * rng.randint(0, 2)) + p + (' ' * rng.randint(0, 2)) for p in parts]
        return '+'.join(parts)
    kind = rng.randint(0, 6)
    if kind == 0:
        return '+'.join(rng.sample(sorted(k for k in KEYS if len(k) == 1 and k.isalpha()), 7))
    if kind == 1:
        return rng.choice(['', '+', 'a+', '+a', 'ctrl++a', ' + '])
    if kind == 2:
        return 'ctrl+' + rand_text(rng, 1, 4)
    if kind == 3:
        return rng.choice(['　a　', 'ctrl+K', 'ÄLT', 'Shift+Ж', '\xa0esc', 'f13', 'pgup'])
    if kind == 4:
        return rand_text(rng, 1, 3)
    if kind == 5:
        return '+'.join(rng.choice(KEY_NAMES) for _ in range(rng.randint(5, 9)))
    return rng.choice(KEY_NAMES) + '+' + rand_text(rng, 1, 2, ASCII)


def rand_keyboard_string(rng, valid=True):
    layout = rng.choice(['us', 'ko_2set', None])
    if valid:
        if layout == 'ko_2set':
            pool = KOREAN * 3 + list('0123456789 .,!?\n-')
        else:
            pool = ASCII + ['\n']
        text = rand_text(rng, 1, rng.choice([5, 20, 60]), pool)
        arg = {'text': text, 'interval_ms': rng.randint(1, 500)}
    else:
        arg = {'text': rand_text(rng, 1, 10), 'interval_ms': rng.randint(1, 500)}
        mutation = rng.randint(0, 9)
        if mutation == 0:
            arg['text'] = ''
        elif mutation == 1:
            arg['text'] = 'a' * rng.choice([2000, 2001])
        elif mutation == 2:
            arg['interval_ms'] = rand_bad_value(rng)
        elif mutation == 3:
            del arg[rng.choice(['text', 'interval_ms'])]
        elif mutation == 4:
            arg['extra'] = 1
        elif mutation == 5:
            arg['text'] = rand_bad_value(rng)
        elif mutation == 6:
            layout = rng.choice(['US', 'ko', 1, None, ''])
            arg['layout'] = layout
            layout = None
        elif mutation == 7:
            arg = rand_bad_value(rng)
        elif mutation == 8:
            arg['interval_ms'] = rand_int(rng)
    if layout is not None and isinstance(arg, dict):
        arg['layout'] = layout
    return arg


def rand_arg(rng, name, valid):
    if name == 'goto':
        if valid:
            return {'x': rng.randint(0, 1919), 'y': rng.randint(0, 1079)}
        return rng.choice([{'x': rand_int(rng), 'y': rand_int(rng)}, {'x': 1}, {'x': 1, 'y': 2, 'z': 3},
                           {'x': 1.0, 'y': 2}, {'x': True, 'y': 0}, rand_bad_value(rng), [1, 2]])
    if name == 'wait':
        return rng.randint(1, 3600000) if valid else rng.choice([rand_int(rng), rand_bad_value(rng)])
    if name in ('click', 'mousedown', 'mouseup'):
        if valid:
            return rng.choice([1, 2, 3, 'right', 'left', 'middle'])
        return rng.choice([0, 4, True, 1.0, 'Right', 'LEFT', None, [1], rand_bad_value(rng)])
    if name in ('keyboard', 'keydown', 'keyup'):
        if valid or rng.random() < .7:
            return rand_combo(rng, valid)
        return rand_bad_value(rng)
    if name == 'keyboard_string':
        return rand_keyboard_string(rng, valid)
    return None if valid else rand_bad_value(rng)


def rand_sequence(rng, valid):
    """valid 이면 규칙을 지키는 시퀀스를, 아니면 무작위로 한두 곳을 어긴 시퀀스를 만든다."""
    steps = []
    length = rng.choice([1, 2, 3, 5, 9, 20])
    seen_goto = False
    for index in range(length):
        if steps and 'wait' not in steps[-1]:
            steps.append({'wait': rng.randint(1, 3600000)})
        name = rng.choice(NAMES)
        if name in ('click', 'mousedown', 'mouseup') and not seen_goto:
            steps.append({'goto': {'x': rng.randint(0, 1919), 'y': rng.randint(0, 1079)}})
            steps.append({'wait': rng.randint(1, 100)})
            seen_goto = True
        if name == 'goto':
            seen_goto = True
        steps.append({name: rand_arg(rng, name, True)})
    if not valid:
        mutation = rng.randint(0, 9)
        pos = rng.randrange(len(steps))
        if mutation <= 3:
            name = next(iter(steps[pos]))
            steps[pos] = {name: rand_arg(rng, name, False)}
        elif mutation == 4:
            steps[pos] = rng.choice([{}, {'goto': {'x': 1, 'y': 1}, 'wait': 1}, [], 'wait', None, 5])
        elif mutation == 5:
            steps[pos] = {rng.choice(['Goto', 'jump', '', rand_text(rng, 1, 5), 'wait ']): 1}
        elif mutation == 6:
            # wait 를 빼서 동작이 연달아 오게 한다.
            steps = [s for s in steps if 'wait' not in s] or steps
        elif mutation == 7:
            steps = [s for s in steps if 'goto' not in s]
            steps.insert(0, {rng.choice(['click', 'mousedown', 'mouseup']): rng.choice([1, 2, 3])})
        elif mutation == 8:
            name = rng.choice(NAMES)
            steps.insert(pos, {name: rand_arg(rng, name, False)})
        else:
            steps.append({rng.choice(NAMES): rand_bad_value(rng)})
    return steps


def compiled(steps):
    out = []
    for step in steps:
        arg = step.argument
        if step.name == 'goto':
            arg = list(arg)
        elif step.name in ('keyboard', 'keydown', 'keyup'):
            arg = [arg[0], list(arg[1])]
        elif step.name == 'keyboard_string':
            chars, ms, layout = arg
            arg = [[[list(stroke) for stroke in strokes] for strokes in chars], ms, layout]
        out.append([step.name, arg])
    return out


def run_case(sequence, width, height, require_wait):
    # 파일에서 다시 읽은 값으로 검증해 C++ 와 같은 입력(JSON 해석 결과)을 보게 한다.
    sequence = json.loads(json.dumps(sequence, ensure_ascii=False))
    case = {'input': sequence, 'width': width, 'height': height, 'require_wait': require_wait}
    try:
        case['compiled'] = compiled(validate_sequence(sequence, width, height, require_wait))
    except ValueError as error:
        case['error'] = str(error)
    return case


def main():
    rng = random.Random(20261126)
    cases = []
    # 고정 사례: 경계·형식 오류.
    fixed = [[], {}, None, 'goto', [{'wait': 1}] * 10000, [{'wait': 1}] * 10001,
             [{'goto': {'x': 1919, 'y': 1079}}, {'wait': 80}, {'click': 1}],
             [{'goto': {'x': 30, 'y': 40}}, {'click': 1}],
             [{'keyboard_string': {'text': '한글 입력 123!', 'interval_ms': 20, 'layout': 'ko_2set'}}],
             [{'keyboard_string': {'text': 'Hello, World!~', 'interval_ms': 20}}],
             [{'keyboard_string': {'text': '뷁ㅘㄳ', 'interval_ms': 1, 'layout': 'ko_2set'}}],
             [{'keyboard_string': {'text': 'a' * 2000, 'interval_ms': 3600000}}],
             [{'release': None}, {'release': None}],
             [{'keyboard': 'ctrl+shift+a+b+c+d+e+f'}], [{'keyboard': 'a+b+c+d+e+f+g'}],
             [{'keyboard': 'A+a+a'}], [{'keyboard': ' ctrl + 　c　'}], [{'keyboard': 'ctrl+K'}],
             [{'keyboard': "it's"}], [{'keyboard': 'say "hi"'}], [{'keyboard': 'both \'"'}], [{'keyboard': 'tab\\'}],
             [{'click': 1}], [{'goto': {'x': 0, 'y': 0}}, {'wait': 1}, {'click': 'middle'}]]
    for sequence in fixed:
        cases.append(run_case(sequence, 1920, 1080, True))
    for _ in range(1800):
        cases.append(run_case(rand_sequence(rng, True), 1920, 1080, True))
    for _ in range(3000):
        cases.append(run_case(rand_sequence(rng, False), 1920, 1080, True))
    for _ in range(300):
        width, height = rng.choice([(1920, 1080), (2, 2), (800, 600)])
        cases.append(run_case(rand_sequence(rng, rng.random() < .5), width, height, rng.random() < .5))
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(json.dumps(cases, ensure_ascii=False, separators=(',', ':')), encoding='utf-8')
    errors = sum('error' in case for case in cases)
    print(f'{len(cases)} cases ({errors} errors) -> {OUT} ({OUT.stat().st_size} bytes)')


if __name__ == '__main__':
    main()
