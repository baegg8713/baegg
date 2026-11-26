// libpi_decision 공유 라이브러리의 구현입니다(순수 계산 계층).
// pi_app/algorithms.py 가 ctypes 로 불러 쓰며(nearest_index·lead_cursor), 라이브러리가 없으면 같은 계산을 하는 Python 대체 구현을 쓴다.
// 그래서 두 구현의 결과(동점 처리·반올림 포함)가 같아야 한다. 상태·I/O 가 없고 넘겨받은 좌표만으로 값을 계산한다.
// 호출 경로: 필드 대상 선택(가장 가까운 후보), 전투 화면의 선행 조준점(battle_vision.attack_cursor → lead_cursor).
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <tuple>

// PI_EXPORT 는 C 이름 그대로(맹글링 없이) 내보내는 선언 접두어입니다.
// ctypes 가 이름으로 함수를 찾으므로 extern "C" 가 필요하고, Windows DLL 은 dllexport 가 있어야 심볼이 보이기 때문입니다.
#ifdef _WIN32
#define PI_EXPORT extern "C" __declspec(dllexport)
#else
#define PI_EXPORT extern "C"
#endif

// pi_nearest 는 origin 에서 가장 가까운 후보의 인덱스를 돌려줍니다.
// 거리가 같을 때 결과가 흔들리지 않도록 (거리, 보조 순위, 입력 순서) 순으로 비교해 항상 같은 후보를 고르게 합니다.
// candidates 는 [x, y, 보조 순위] 세 값씩 count 개가 이어진 배열이고, origin 은 [x, y] 다(같은 좌표계).
// count 가 0 이면 count 를 돌려준다(Python 쪽은 빈 목록이면 부르지 않고 None 을 돌려준다).
PI_EXPORT size_t pi_nearest(const double* origin, const double* candidates, size_t count) {
    auto best = std::make_tuple(std::numeric_limits<double>::infinity(), 0.0, count);
    for (size_t index = 0; index < count; ++index) {
        const auto* p = candidates + index * 3;
        const auto key = std::make_tuple(std::hypot(p[0] - origin[0], p[1] - origin[1]), p[2], index);
        best = std::min(best, key);
    }
    return std::get<2>(best);
}

// pi_attack_cursor 는 target(적 부대 중앙)에서 own(아군 부대) 쪽으로 lead 만큼 당긴 클릭 위치를 데스크톱 픽셀로 계산합니다.
// 적 중앙을 그대로 찍지 않고 아군 쪽으로 당겨 찍는 선행 조준점이며, 당긴 점이 두 부대 사이 선분과 플레이 영역 밖으로
// 나가면 엉뚱한 곳(UI·화면 밖)을 누르게 되므로 둘 다로 이동 비율을 제한합니다.
// 좌표: own·target·bounds 는 캡처 프레임 픽셀(1280×720), scale 은 프레임→데스크톱 배율(x, y), lead 는 데스크톱 픽셀 거리.
// bounds = [left, top, right, bottom](right·bottom 은 제외 경계, battle_vision.PLAYFIELD). out 에 [x, y] 데스크톱 픽셀을 쓴다.
PI_EXPORT void pi_attack_cursor(const double* own, const double* target, double lead,
                               const double* scale, const double* bounds, int* out) {
    double vector[2]{own[0] - target[0], own[1] - target[1]};
    // 거리를 데스크톱 픽셀로 재야 lead(데스크톱 픽셀)와 단위가 맞는다(x·y 배율이 다를 수 있다).
    const auto distance = std::hypot(vector[0] * scale[0], vector[1] * scale[1]);
    // 1.0 을 넘지 않게 해 아군 위치를 지나치지 않는다. 두 점이 같으면 이동하지 않는다.
    double fraction = distance ? std::min(1.0, lead / distance) : 0.0;
    for (size_t axis = 0; axis < 2; ++axis) {
        if (vector[axis] != 0) {
            // 이동 방향의 경계까지 남은 비율로 자른다. 오른쪽·아래 경계는 제외 경계라, 데스크톱 1픽셀(1/scale 프레임 픽셀)
            // 안쪽을 경계로 써 반올림 뒤에도 영역 안에 남게 한다.
            // target 이 이미 영역 밖이면 이 비율이 음수가 되어 반대 방향으로 움직일 수 있는 것으로 보인다(호출자가 영역 안 target 을 준다고 가정).
            const auto edge = vector[axis] > 0 ? bounds[axis + 2] - 1 / scale[axis] : bounds[axis];
            fraction = std::min(fraction, (edge - target[axis]) / vector[axis]);
        }
    }
    // 프레임 픽셀에서 이동한 뒤 배율을 곱해 데스크톱 픽셀로 바꾸고 가장 가까운 정수로 반올림한다.
    // nearbyint(기본 짝수 반올림)와 Python round 는 .5 처리 방식이 같다.
    for (size_t axis = 0; axis < 2; ++axis)
        out[axis] = static_cast<int>(std::nearbyint((target[axis] + vector[axis] * fraction) * scale[axis]));
}
