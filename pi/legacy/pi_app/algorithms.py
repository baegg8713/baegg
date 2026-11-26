"""대상 선택과 공격 조준점의 순수 계산입니다. 빌드된 Pi 에서는 C++ 구현(libpi_decision)을 씁니다.

계층: 순수 계산. 상태를 갖지 않고 넘겨받은 좌표만으로 결과를 돌려줍니다.
부르는 쪽: hunting.Hunter.tick(nearest_index, 필드 몬스터 선택), battle_vision.attack_cursor(lead_cursor, 전투 조준점).
부르는 것: native/decision_math.cpp 의 pi_nearest·pi_attack_cursor(ctypes). 라이브러리가 없으면 같은 식의 파이썬 구현으로 대신합니다.
두 구현은 결과가 같도록 맞춰져 있습니다(동점 처리는 입력 순서, 반올림은 둘 다 짝수 반올림).
"""
import ctypes as ct
from math import dist, hypot
import os
from pathlib import Path


# _pair·_bounds·_pixels 는 C 함수에 넘길 고정 길이 배열 타입입니다.
# ctypes 는 파이썬 tuple 을 포인터 인자로 바로 넘길 수 없어 매 호출마다 이 타입으로 감쌉니다(좌표 2개, 경계 4개, 출력 정수 픽셀 2개).
_pair = ct.c_double * 2
_bounds = ct.c_double * 4
_pixels = ct.c_int * 2
# _directory·_default_library 는 start_pi.sh 가 CMake 로 빌드한 공유 라이브러리의 기본 위치입니다.
# Windows 개발 환경에서도 같은 코드를 쓰려고 확장자를 OS 로 고릅니다.
_directory = Path(__file__).resolve().parents[1] / 'native' / 'build'
_default_library = _directory / ('pi_decision.dll' if os.name == 'nt' else 'libpi_decision.so')
# _override 는 PI_DECISION_LIBRARY 환경 변수로 지정한 다른 빌드 산출물 경로입니다(DEVELOPMENT.md).
# 지정했는데 파일이 없으면 CDLL 이 import 시점에 OSError 를 내어, 조용히 파이썬 구현으로 넘어가지 않습니다.
_override = os.environ.get('PI_DECISION_LIBRARY')
# _native 는 불러온 C 라이브러리이고, 기본 경로에 빌드 결과가 없으면 None 입니다(파이썬 구현 사용).
# 테스트·개발 PC 처럼 C++ 빌드가 없는 환경에서도 앱과 테스트가 돌게 하려는 선택입니다.
_native = ct.CDLL(str(_override or _default_library)) if _override or _default_library.is_file() else None

if _native:
    # argtypes/restype 을 지정하지 않으면 ctypes 가 반환값을 int 로, size_t·double 인자를 잘못된 크기로 넘긴다.
    _double_ptr = ct.POINTER(ct.c_double)
    _native.pi_nearest.argtypes = (_double_ptr, _double_ptr, ct.c_size_t)
    _native.pi_nearest.restype = ct.c_size_t
    _native.pi_attack_cursor.argtypes = (_double_ptr, _double_ptr, ct.c_double, _double_ptr, _double_ptr,
                                        ct.POINTER(ct.c_int))
    _native.pi_attack_cursor.restype = None


def nearest_index(origin, candidates):
    """nearest_index 는 (x, y, 보조 순위) 후보 중 origin 에 가장 가까운 것의 인덱스를 돌려줍니다.
    거리가 같으면 보조 순위(필드에서는 객체 ID)로, 그것도 같으면 입력 순서로 정해 매 틱 같은 대상을 고르게 합니다.
    좌표는 게임 좌표(유클리드 거리)이고, 후보가 없으면 None 입니다.
    """
    if not candidates:
        return None
    if _native:
        # C 쪽은 [x0,y0,r0, x1,y1,r1, …] 로 평탄화한 double 배열을 받는다.
        rows = (ct.c_double * (3 * len(candidates)))(*(value for row in candidates for value in row))
        return _native.pi_nearest(_pair(*origin), rows, len(candidates))
    return min(range(len(candidates)), key=lambda i: (dist(origin, candidates[i][:2]), candidates[i][2]))


def lead_cursor(own, target, lead, scales, bounds):
    """lead_cursor 는 대상 부대 중앙에서 내 부대 쪽으로 lead 만큼 당긴 노트북 커서 좌표를 돌려줍니다.
    부대 중앙을 그대로 찍으면 적 부대 안쪽을 클릭하게 되어, 앞쪽(내 쪽) 가장자리를 노리려고 당깁니다.
    당긴 거리는 내 부대 중심(선분 끝)과 전투 화면 경계(bounds)를 넘지 않게 줄입니다.
    own·target·bounds(left, top, right, bottom; right·bottom 제외)는 수신 프레임 픽셀, lead 는 노트북(1920×1080) 픽셀,
    scales 는 축별 프레임→노트북 배율, 반환값은 노트북 정수 픽셀 (x, y) 입니다.
    """
    if _native:
        output = _pixels()
        _native.pi_attack_cursor(_pair(*own), _pair(*target), lead, _pair(*scales), _bounds(*bounds), output)
        return tuple(output)
    vector = tuple(a - b for a, b in zip(own, target))
    # 거리는 노트북 픽셀로 재야 lead(노트북 픽셀)와 같은 단위가 된다. 1 을 넘지 않게 해 내 부대 중심을 지나치지 않는다.
    distance = hypot(*(delta * scale for delta, scale in zip(vector, scales)))
    fraction = min(1, lead / distance) if distance else 0
    for pixel, delta, low, high, scale in zip(target, vector, bounds[:2], bounds[2:], scales):
        if delta:
            # 오른쪽/아래 경계는 제외(exclusive)이므로 노트북 1픽셀(=1/scale 프레임 픽셀)만큼 안쪽을 한계로 둔다.
            edge = high - 1 / scale if delta > 0 else low
            # 주의: target 이 이미 경계 밖이면 이 값이 음수가 되어 내 부대 반대쪽으로 밀릴 수 있다(호출자가 경계 안 target 을 준다는 가정).
            fraction = min(fraction, (edge - pixel) / delta)
    # 파이썬 round 와 C++ nearbyint(기본 반올림 모드) 모두 .5 를 짝수로 보내 두 구현 결과가 같다.
    return tuple(round((pixel + delta * fraction) * scale) for pixel, delta, scale in zip(target, vector, scales))
