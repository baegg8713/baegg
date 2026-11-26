"""UI 전투 입력 검사(tests/ui/test_battle_inputs_check.cpp)와 편집기 변환 문구의 기대값을 Python 원본으로 확인합니다.

실행: cd pi/legacy && PYTHONPATH=/tmp/shim:. python3 ../tests/golden/ui_battle_inputs.py
출력 문구를 C++ 테스트에 리터럴로 적었다(데이터 파일은 만들지 않는다).
"""
import copy

from pi_app.battle_inputs import BattleInputs


def check(label, mutate):
    data = copy.deepcopy(BattleInputs().data)
    mutate(data)
    try:
        BattleInputs.validate(data)
        print(label, '-> ok')
    except Exception as error:  # noqa: BLE001 - 문구 확인용
        print(label, '->', type(error).__name__, error)


check('lead 2201', lambda d: d['targets'][1].update(lead_px=2201))
check('pan True', lambda d: d['targets'][0].update(pan_ms=True))
check('attack wait only', lambda d: d['targets'][2].update(attack=[{'wait': 10}]))
check('gap -1', lambda d: d.update(retreat_gap_ms=-1))
check('two targets', lambda d: d['targets'].pop())
check('attack/return no wait', lambda d: d['targets'][0].update(attack=[{'keyboard': 'e'}], **{'return': [{'keyboard': '3'}]}))
check('start click without wait', lambda d: d['start'].append({'click': 1}))
check('default', lambda d: None)

for text in ['a', '1,2,3', '5', '1, 2']:
    try:
        x, y = map(int, text.split(','))
        print(repr(text), '->', x, y)
    except ValueError as error:
        print(repr(text), '->', error)
for text in ['abc']:
    try:
        float(text)
    except ValueError as error:
        print(repr(text), '->', error)
print(f'{-70.0:+g}', f'{12.5:+g}')
