/*
 * [파일 개요: decide/screen_mapping.hpp]
 * (앱으로서 설명) 패킷으로 받은 "게임 좌표"(타일 단위, 내 캐릭터와 몬스터의 위치)를 노트북 화면의 "픽셀 좌표"로 바꾸는
 *   변환식입니다. 자동 사냥이 몬스터를 우클릭하려면 "몬스터가 화면 어디에 그려졌는가"를 알아야 하는데, 게임은 그것을
 *   알려 주지 않으므로 사용자가 좌표 보정(CornerCalibration)을 해서 변환 계수를 구해 둡니다. 결과는
 *   ~/.config/pi-packet/mapping.json 에 저장됩니다(저장 adapter 가 원자적으로 씀).
 * (개발지식을 위한 설명) 아핀 변환(affine transform): screen_x = a·dx + b·dy + c, screen_y = d·dx + e·dy + f.
 *   dx, dy 는 "몬스터 - 내 캐릭터" 게임 좌표 차이입니다. 내 캐릭터는 항상 화면 중앙(960,540)에 그려지므로
 *   (카메라가 캐릭터를 따라감) 차이만으로 위치가 정해집니다. 거상은 등각(isometric, 마름모 타일) 시점이라
 *   x 화면 좌표가 dx 와 dy 둘 다에 영향을 받습니다 - 그래서 계수가 2×2 행렬 + 절편 형태입니다.
 * (언어/문법 설명) std::array<T, N> 은 크기가 고정된 배열을 값 타입으로 다루는 표준 컨테이너입니다(복사·비교 가능).
 */
// 내 캐릭터 기준 게임 좌표 → 노트북 화면 픽셀 아핀 변환입니다.
// 원본: legacy/pi_app/mapping.py(ScreenMapping). 파일 형식(mapping.json)은 Python 판과 같다.
// 화면 기준: 1920×1080, 배율 100%, 내 캐릭터는 항상 (960,540), 게임 영역은 레터박스를 뺀 (240,0)~(1680,1080).
#pragma once

#include <array>  // (언어/문법 설명) <array>: std::array. C 배열과 달리 크기를 알고(size()), 대입·반환이 된다.
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "messages/common.hpp"

namespace pi::decide {

// kMonsterClickBounds 는 자동 우클릭 최종 좌표가 들어가야 하는 범위(left, top, right, bottom, 양끝 포함)입니다.
// 게임 영역 가장자리에 UI 가 겹쳐 있어 그 위를 누르면 몬스터 대신 UI 를 누르게 되므로 안쪽으로 좁혔다.
// 왼쪽은 초상화 열(x 246~366)을 누르지 않도록 오른쪽 끝에서 여유 34px 를 더 둔 400 이다.
inline constexpr int kMonsterClickBounds[4] = {400, 75, 1600, 890};  // (언어/문법 설명) inline constexpr 고정 C 배열. {left, top, right, bottom} 순서이고 양끝 포함 범위다.

// kGameViewport 는 레터박스를 뺀 게임 표시 영역입니다(left, top, right, bottom; right·bottom 제외).
// 이 기준이 아닌 옛 보정은 좌표가 어긋나므로 불러올 때 버린다(decision.__init__).
inline constexpr std::array<double, 4> kGameViewport = {240, 0, 1680, 1080};

/*
 * (앱으로서 설명) 화면 매핑 설정 전체를 담는 구조체이며 mapping.json 한 파일과 1:1 입니다.
 *   흐름: (1) 좌표 보정이 기준점(samples)을 만든다 → (2) fit() 이 계수(x_coeff, y_coeff)를 구한다
 *   → (3) 사냥 중 click_target() 이 몬스터 게임 좌표를 우클릭 픽셀로 바꾼다 → (4) 범위를 벗어나면 예외로 거부.
 *   y_offset(-80)은 캐릭터 발밑 좌표보다 몸통 쪽을 누르기 위한 보정입니다(사용자가 UI 에서 조정).
 * (개발지식을 위한 설명) 최소제곱법(least squares): 기준점이 3개보다 많고 측정 오차가 있으면 모든 점을 정확히 지나는
 *   식이 없으므로, 오차 제곱합이 최소인 계수를 고릅니다. 정규방정식 (AᵀA)c = Aᵀb 를 풀면 그 계수가 나옵니다.
 *   max_error 는 그렇게 맞춘 식이 기준점에서 얼마나 벗어나는지(최악 오차, px)로 보정 품질 지표입니다.
 * (언어/문법 설명) 멤버 함수가 있는 struct(= 기본 public 인 class). const 멤버 함수는 객체를 바꾸지 않고,
 *   static 멤버 함수(from_json)는 객체 없이 부르는 생성 함수(팩토리)입니다.
 */
// ScreenMapping 은 보정 계수와 출력 설정입니다(Python dataclass 와 같은 필드).
// 필드 그대로 mapping.json 에 저장·복원하므로 이름을 바꾸면 기존 설정 파일을 읽지 못한다.
// samples 항목은 [게임 dx, 게임 dy, 화면 x, 화면 y], x_coeff·y_coeff 는 (dx 계수, dy 계수, 절편)이다.
struct ScreenMapping {
    double width = 1920;
    double height = 1080;
    double y_offset = -80.0;      // 자동 우클릭 출력에만 더하는 Y px
    std::array<double, 4> viewport = kGameViewport;
    std::optional<std::array<double, 3>> x_coeff;  // (언어/문법 설명) optional<array<double,3>>: 보정 전에는 계수가 "없음" 상태라 optional 로 감싼다.
    std::optional<std::array<double, 3>> y_coeff;
    std::vector<std::array<double, 4>> samples;  // (언어/문법 설명) vector<array<double,4>>: 길이 가변 목록의 각 원소가 숫자 4개 고정 배열.
    std::optional<double> max_error;
    std::string method = "anchors";
    std::string offset_unit = "screen_pixels";

    // fit 은 samples 로 계수를 최소제곱(정규방정식 + 3×3 가우스-조르당)으로 구합니다.
    // 실패하면 계수를 비워 반쯤 갱신된 계수로 클릭하지 않게 한다. 실패는 DecisionError.
    void fit();

    // project 는 내 좌표 (px,py) 기준 대상 (mx,my) 의 화면 픽셀을 돌려줍니다(y_offset 미포함).
    // 원점을 화면 중앙에 고정해 옛 설정의 절편 오차가 클릭 위치를 밀지 않게 한다. check_bounds 면 viewport 밖은 DecisionError.
    msg::PointI project(double px, double py, double mx, double my, bool check_bounds = true) const;  // (언어/문법 설명) 기본 인자(check_bounds = true)는 선언에만 쓴다. 끝의 const 는 "이 멤버 함수는 멤버를 바꾸지 않음".

    // check_point 는 (x,y) 가 화면 안이고 viewport 안인지 검사합니다(밖이면 DecisionError).
    // 영역 밖 좌표를 잘라 보내면 의도하지 않은 곳을 누르므로 자르지 않고 거부한다.
    void check_point(int x, int y) const;

    // click_target 은 자동 우클릭 좌표(project + y_offset)를 돌려줍니다.
    // 오프셋을 더한 실제 출력 좌표로만 viewport·kMonsterClickBounds 를 검사해야 해서 project 와 따로 둔다.
    msg::PointI click_target(double px, double py, double mx, double my) const;

    // to_json 은 Python asdict 와 같은 키 순서의 JSON 입니다(mapping.json 저장용).
    // 기존 Python 판 설정과 같은 모양으로 저장해 두 판이 서로의 파일을 읽게 한다.
    nlohmann::ordered_json to_json() const;  // (언어/문법 설명) nlohmann::ordered_json: 키를 넣은 순서대로 저장하는 JSON(기본 json 은 이름순). Python dict 순서와 맞추려고 쓴다.

    // from_json 은 mapping.json 내용으로 만들고, samples 가 있으면 계수를 다시 맞춥니다(Python ScreenMapping.load).
    // 모르는 키·형식 오류는 DecisionError(Python TypeError 문구 흉내).
    static ScreenMapping from_json(const nlohmann::json& data);  // (언어/문법 설명) static 멤버 함수: ScreenMapping::from_json(data) 처럼 객체 없이 호출하는 이름 있는 생성자(named constructor) 관용구.
};

}  // namespace pi::decide
