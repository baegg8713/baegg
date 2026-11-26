// 내 캐릭터 기준 게임 좌표 → 노트북 화면 픽셀 아핀 변환입니다.
// 원본: legacy/pi_app/mapping.py(ScreenMapping). 파일 형식(mapping.json)은 Python 판과 같다.
// 화면 기준: 1920×1080, 배율 100%, 내 캐릭터는 항상 (960,540), 게임 영역은 레터박스를 뺀 (240,0)~(1680,1080).
#pragma once

#include <array>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "messages/common.hpp"

namespace pi::decide {

// kMonsterClickBounds 는 자동 우클릭 최종 좌표가 들어가야 하는 범위(left, top, right, bottom, 양끝 포함)입니다.
// 게임 영역 가장자리에 UI 가 겹쳐 있어 그 위를 누르면 몬스터 대신 UI 를 누르게 되므로 안쪽으로 좁혔다.
inline constexpr int kMonsterClickBounds[4] = {250, 75, 1600, 890};

// kGameViewport 는 레터박스를 뺀 게임 표시 영역입니다(left, top, right, bottom; right·bottom 제외).
// 이 기준이 아닌 옛 보정은 좌표가 어긋나므로 불러올 때 버린다(decision.__init__).
inline constexpr std::array<double, 4> kGameViewport = {240, 0, 1680, 1080};

// ScreenMapping 은 보정 계수와 출력 설정입니다(Python dataclass 와 같은 필드).
// 필드 그대로 mapping.json 에 저장·복원하므로 이름을 바꾸면 기존 설정 파일을 읽지 못한다.
// samples 항목은 [게임 dx, 게임 dy, 화면 x, 화면 y], x_coeff·y_coeff 는 (dx 계수, dy 계수, 절편)이다.
struct ScreenMapping {
    double width = 1920;
    double height = 1080;
    double y_offset = -80.0;      // 자동 우클릭 출력에만 더하는 Y px
    std::array<double, 4> viewport = kGameViewport;
    std::optional<std::array<double, 3>> x_coeff;
    std::optional<std::array<double, 3>> y_coeff;
    std::vector<std::array<double, 4>> samples;
    std::optional<double> max_error;
    std::string method = "anchors";
    std::string offset_unit = "screen_pixels";

    // fit 은 samples 로 계수를 최소제곱(정규방정식 + 3×3 가우스-조르당)으로 구합니다.
    // 실패하면 계수를 비워 반쯤 갱신된 계수로 클릭하지 않게 한다. 실패는 DecisionError.
    void fit();

    // project 는 내 좌표 (px,py) 기준 대상 (mx,my) 의 화면 픽셀을 돌려줍니다(y_offset 미포함).
    // 원점을 화면 중앙에 고정해 옛 설정의 절편 오차가 클릭 위치를 밀지 않게 한다. check_bounds 면 viewport 밖은 DecisionError.
    msg::PointI project(double px, double py, double mx, double my, bool check_bounds = true) const;

    // check_point 는 (x,y) 가 화면 안이고 viewport 안인지 검사합니다(밖이면 DecisionError).
    // 영역 밖 좌표를 잘라 보내면 의도하지 않은 곳을 누르므로 자르지 않고 거부한다.
    void check_point(int x, int y) const;

    // click_target 은 자동 우클릭 좌표(project + y_offset)를 돌려줍니다.
    // 오프셋을 더한 실제 출력 좌표로만 viewport·kMonsterClickBounds 를 검사해야 해서 project 와 따로 둔다.
    msg::PointI click_target(double px, double py, double mx, double my) const;

    // to_json 은 Python asdict 와 같은 키 순서의 JSON 입니다(mapping.json 저장용).
    // 기존 Python 판 설정과 같은 모양으로 저장해 두 판이 서로의 파일을 읽게 한다.
    nlohmann::ordered_json to_json() const;

    // from_json 은 mapping.json 내용으로 만들고, samples 가 있으면 계수를 다시 맞춥니다(Python ScreenMapping.load).
    // 모르는 키·형식 오류는 DecisionError(Python TypeError 문구 흉내).
    static ScreenMapping from_json(const nlohmann::json& data);
};

}  // namespace pi::decide
