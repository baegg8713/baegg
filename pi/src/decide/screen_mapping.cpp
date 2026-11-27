/*
 * [파일 개요: decide/screen_mapping.cpp]
 * (앱으로서 설명) 화면 매핑의 계산(fit/project/click_target)과 mapping.json 읽기/쓰기 구현입니다.
 *   잘못된 입력은 DecisionError(decide/errors.hpp)로 던지고, 그 문구는 그대로 사용자 화면에 표시됩니다.
 * (개발지식을 위한 설명) "자르지 않고 거부한다": 계산된 좌표가 화면 밖이면 가장자리로 잘라 보내지 않고 예외로 멈춥니다.
 *   자동 입력 프로그램에서 엉뚱한 곳을 누르는 것은 아무것도 안 하는 것보다 위험하기 때문입니다(fail-safe).
 */
// 화면 매핑 구현입니다(screen_mapping.hpp 설명 참고).
#include "decide/screen_mapping.hpp"

#include <cmath>

#include "decide/errors.hpp"
#include "decide/pyfmt.hpp"

namespace pi::decide {

namespace {

/*
 * (개발지식을 위한 설명) 가우스-조르당 소거법: 첨가행렬 [A | b] 를 만든 뒤 각 열(col)마다
 *   (1) 그 열 절댓값이 가장 큰 행을 피벗으로 골라 위로 바꾸고(부분 피벗팅: 작은 수로 나눠 오차가 커지는 것을 막음)
 *   (2) 피벗 행을 피벗 값으로 나눠 1 로 만들고 (3) 다른 모든 행에서 그 열을 0 으로 지웁니다.
 *   끝나면 왼쪽이 단위행렬이 되고 오른쪽 열(rows[r][3])이 해입니다. 피벗이 0 에 가까우면(1e-9) 기준점이 한 직선 위에
 *   있어 해가 하나로 정해지지 않는 것(특이행렬)이므로 사용자에게 다른 방향의 기준점을 요구합니다.
 * (언어/문법 설명) 인자 matrix·values 를 값으로 받아 함수 안의 사본만 바뀝니다. 2차원 배열은 array<array<...>> 중첩.
 */
// solve 는 3×3 연립방정식을 부분 피벗 가우스-조르당으로 풉니다(mapping.solve).
// numpy 없이 정규방정식을 풀던 Python 구현과 같은 순서로 계산해 같은 계수를 얻으려고 옮겼다.
std::array<double, 3> solve(std::array<std::array<double, 3>, 3> matrix, std::array<double, 3> values) {
    std::array<std::array<double, 4>, 3> rows{};  // (언어/문법 설명) {} 값 초기화: 모든 원소를 0 으로 채운다.
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) rows[r][c] = matrix[r][c];
        rows[r][3] = values[r];
    }
    for (int col = 0; col < 3; ++col) {
        // Python max(range(col,3), key=abs) 는 같은 값이면 앞 행을 고른다.
        int pivot = col;
        for (int r = col + 1; r < 3; ++r)
            if (std::fabs(rows[r][col]) > std::fabs(rows[pivot][col])) pivot = r;
        std::swap(rows[col], rows[pivot]);  // (언어/문법 설명) std::swap: 두 값(여기선 행 배열 전체)을 맞바꾼다.
        const double divisor = rows[col][col];
        if (std::fabs(divisor) < 1e-9) throw DecisionError("기준점이 일직선입니다. 서로 다른 방향에서 3개 이상 지정하세요.");  // (언어/문법 설명) throw: 예외를 던져 함수를 즉시 빠져나간다. 호출 쪽(판단 계층)이 잡아 사용자 문구로 보여 준다.
        for (auto& v : rows[col]) v = v / divisor;  // (언어/문법 설명) auto& v: 참조로 순회해야 배열 원소 자체가 바뀐다(auto v 면 사본만 바뀜).
        for (int r = 0; r < 3; ++r) {
            if (r == col) continue;
            const double factor = rows[r][col];
            for (int k = 0; k < 4; ++k) rows[r][k] = rows[r][k] - factor * rows[col][k];
        }
    }
    return {rows[0][3], rows[1][3], rows[2][3]};
}

// number_json 은 정수 값이면 JSON 정수로, 아니면 실수로 씁니다.
// Python 이 int 로 들고 있던 값(width·viewport)을 파일에 "1920" 그대로 남기려고 둡니다.
nlohmann::ordered_json number_json(double value) {
    if (std::isfinite(value) && value == std::floor(value) && std::fabs(value) < 9e15)  // (언어/문법 설명) std::floor: 내림. 값이 정수와 같으면 정수로 저장해 파일에 "1920.0" 대신 "1920" 이 남게 한다.
        return static_cast<long long>(value);  // (언어/문법 설명) long long 을 ordered_json 반환 타입으로 return 하면 암시적 변환으로 JSON 정수가 된다.
    return value;
}

// type_error 는 Python dataclass 생성자 오류와 비슷한 문구의 DecisionError 를 만듭니다.
// 설정 파일이 깨졌을 때 로그 문구가 Python 판과 비슷하게 보이도록 둡니다.
DecisionError type_error(const std::string& detail) { return DecisionError(detail); }

// number 는 설정 값이 숫자인지 확인해 double 로 꺼냅니다.
// 깨진 mapping.json 을 조용히 0 으로 읽지 않고 읽기 실패 로그로 드러내려고 둡니다.
double number(const nlohmann::json& value, const char* key) {  // (언어/문법 설명) const char* key: C 문자열 인자. std::string("...") + key 로 이어 붙인다.
    if (!value.is_number()) throw type_error(std::string("mapping field '") + key + "' must be a number");
    return value.get<double>();
}

}  // namespace

/*
 * (앱으로서 설명) 보정 기준점(samples)으로 화면 매핑 계수를 구합니다. 실패하면 계수를 비운 채 예외를 던져
 *   어설픈 계수로 클릭하는 일을 막습니다(그래서 시작하자마자 reset()).
 * (개발지식을 위한 설명) 각 기준점 v = (dx, dy, 1). 정규방정식 행렬 N = Σ vᵀv (3×3), 우변 bx = Σ v·screen_x, by = Σ v·screen_y.
 *   N·cx = bx, N·cy = by 를 각각 풀어 x, y 식의 계수를 얻습니다(x 와 y 는 독립된 두 회귀).
 *   마지막에 각 기준점의 재투영 오차(맞춘 식 결과 - 실제 화면 좌표)의 최댓값을 max_error 로 남깁니다.
 *   합은 Python 과 같은 비트를 내려고 py_sum(보정 합)을 씁니다.
 */
void ScreenMapping::fit() {
    x_coeff.reset();  // (언어/문법 설명) optional::reset(): 값을 지워 빈 상태로 만든다.
    y_coeff.reset();
    if (samples.size() < 3) throw DecisionError("기준점이 3개 이상 필요합니다.");
    std::vector<std::array<double, 3>> vectors;
    for (const auto& s : samples) vectors.push_back({s[0], s[1], 1});  // (언어/문법 설명) push_back({a,b,c}): 중괄호 목록으로 array<double,3> 원소를 바로 만들어 추가한다.
    std::array<std::array<double, 3>, 3> normal{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            std::vector<double> terms;
            for (const auto& v : vectors) terms.push_back(v[i] * v[j]);
            normal[i][j] = py_sum(terms);
        }
    std::array<double, 3> bx{}, by{};
    for (int i = 0; i < 3; ++i) {
        std::vector<double> tx, ty;
        for (std::size_t k = 0; k < samples.size(); ++k) {
            tx.push_back(vectors[k][i] * samples[k][2]);
            ty.push_back(vectors[k][i] * samples[k][3]);
        }
        bx[i] = py_sum(tx);
        by[i] = py_sum(ty);
    }
    const auto cx = solve(normal, bx);  // (언어/문법 설명) const auto: 반환 타입(std::array<double,3>)을 컴파일러가 추론한다.
    const auto cy = solve(normal, by);
    for (double c : cx)
        if (!std::isfinite(c)) throw DecisionError("유효하지 않은 기준점입니다.");  // (언어/문법 설명) std::isfinite: NaN·무한대가 아니면 true. 계산 실패 결과로 클릭하지 않게 검사한다.
    for (double c : cy)
        if (!std::isfinite(c)) throw DecisionError("유효하지 않은 기준점입니다.");
    x_coeff = cx;
    y_coeff = cy;
    double worst = 0;
    bool first = true;
    for (std::size_t k = 0; k < samples.size(); ++k) {
        const auto& v = vectors[k];
        const double ex = py_sum({cx[0] * v[0], cx[1] * v[1], cx[2] * v[2]}) - samples[k][2];  // (언어/문법 설명) py_sum({...}): 중괄호 목록이 std::vector<double> 임시 객체로 변환되어 넘어간다.
        const double ey = py_sum({cy[0] * v[0], cy[1] * v[1], cy[2] * v[2]}) - samples[k][3];
        const double error = py_hypot(ex, ey);
        if (first || error > worst) worst = error;
        first = false;
    }
    max_error = worst;
}

/*
 * (앱으로서 설명) 내 좌표 (px,py) 와 대상 좌표 (mx,my) 로 대상의 화면 픽셀을 계산합니다.
 *   원점은 항상 화면 중앙(width/2, height/2)에 고정하고 절편(계수[2])은 쓰지 않습니다 - 내 캐릭터가 언제나 화면 중앙에
 *   있다는 사실이 보정 측정보다 정확하기 때문입니다.
 * (언어/문법 설명) (*x_coeff)[0]: optional 안의 배열을 * 로 꺼낸 뒤 [0] 원소 접근. 괄호가 없으면 연산자 우선순위가 달라진다.
 */
msg::PointI ScreenMapping::project(double px, double py, double mx, double my, bool check_bounds) const {
    if (!x_coeff || !y_coeff) throw DecisionError("좌표 보정을 먼저 완료하세요.");
    const double dx = mx - px, dy = my - py;  // (언어/문법 설명) 한 선언문에 두 const 변수를 함께 정의.
    const int x = py_round_int(width / 2 + (*x_coeff)[0] * dx + (*x_coeff)[1] * dy);
    const int y = py_round_int(height / 2 + (*y_coeff)[0] * dx + (*y_coeff)[1] * dy);
    if (check_bounds) check_point(x, y);
    return {x, y};
}

void ScreenMapping::check_point(int x, int y) const {
    const auto [left, top, right, bottom] = viewport;  // (언어/문법 설명) 구조적 바인딩: std::array 의 네 원소를 이름 있는 변수 4개로 풀어 받는다(C++17).
    if (!(0 <= x && x < width && 0 <= y && y < height && left <= x && x < right && top <= y && y < bottom))
        throw DecisionError("게임 화면 밖의 대상입니다.");
}

/*
 * (앱으로서 설명) 자동 사냥이 실제로 우클릭할 좌표입니다. project 결과에 y_offset 을 더한 "최종" 좌표로 범위를 검사해야
 *   하므로 project 에서는 검사를 끄고(false) 여기서 두 번 검사합니다: 게임 영역(viewport) 그리고 더 좁은
 *   몬스터 클릭 범위(kMonsterClickBounds, 가장자리 UI 회피). 범위 밖이면 Hunter 가 그 몬스터를 건너뜁니다.
 */
msg::PointI ScreenMapping::click_target(double px, double py, double mx, double my) const {
    auto point = project(px, py, mx, my, false);
    point.y = py_round_int(point.y + y_offset);
    check_point(point.x, point.y);
    if (!(kMonsterClickBounds[0] <= point.x && point.x <= kMonsterClickBounds[2] && kMonsterClickBounds[1] <= point.y &&
          point.y <= kMonsterClickBounds[3]))
        throw DecisionError("몬스터 클릭 범위 밖의 대상입니다.");
    return point;
}

nlohmann::ordered_json ScreenMapping::to_json() const {
    nlohmann::ordered_json out;  // (언어/문법 설명) ordered_json 은 operator[] 로 키를 만들며 값을 대입한다(Python dict 와 비슷).
    out["width"] = number_json(width);
    out["height"] = number_json(height);
    out["y_offset"] = y_offset;
    out["viewport"] = nlohmann::ordered_json::array();
    for (double v : viewport) out["viewport"].push_back(number_json(v));
    auto coeff = [](const std::optional<std::array<double, 3>>& c) {  // (언어/문법 설명) 람다(lambda) 식: [] 는 캡처 없음, (인자) 와 본문으로 이름 없는 함수 객체를 만든다. 두 return 의 타입이 같아야 한다.
        if (!c) return nlohmann::ordered_json();  // (앱으로서 설명) 계수가 없으면 JSON null 로 저장(Python 의 None).
        return nlohmann::ordered_json::array({(*c)[0], (*c)[1], (*c)[2]});
    };
    out["x_coeff"] = coeff(x_coeff);
    out["y_coeff"] = coeff(y_coeff);
    out["samples"] = nlohmann::ordered_json::array();
    for (const auto& s : samples) {
        auto row = nlohmann::ordered_json::array();
        for (double v : s) row.push_back(number_json(v));
        out["samples"].push_back(row);
    }
    out["max_error"] = max_error ? nlohmann::ordered_json(*max_error) : nlohmann::ordered_json();  // (언어/문법 설명) 삼항 연산자의 두 결과를 같은 타입(ordered_json)으로 맞추려고 양쪽 모두 명시적으로 만든다.
    out["method"] = method;
    out["offset_unit"] = offset_unit;
    return out;
}

/*
 * (앱으로서 설명) mapping.json 을 읽어 ScreenMapping 을 만듭니다. 키마다 타입을 검사하고 모르는 키가 있으면 거부합니다
 *   (Python dataclass(**data) 의 동작 흉내). 기준점이 있으면 계수를 저장된 값이 아니라 기준점으로 다시 계산합니다.
 * (개발지식을 위한 설명) 외부 파일은 언제든 깨질 수 있는 "신뢰할 수 없는 입력"이므로, 조용히 기본값으로 채우지 않고
 *   예외로 드러냅니다. 읽기 실패는 저장/판단 계층이 로그로 남기고 기본값으로 시작합니다.
 * (언어/문법 설명) 반복자(iterator) for 문: it.key()/it.value() 로 JSON 객체의 키·값 쌍을 순회합니다.
 */
ScreenMapping ScreenMapping::from_json(const nlohmann::json& data) {
    if (!data.is_object()) throw type_error("argument after ** must be a mapping, not " + std::string(data.type_name()));
    ScreenMapping mapping;
    for (auto it = data.begin(); it != data.end(); ++it) {
        const auto& key = it.key();
        const auto& value = it.value();
        if (key == "width") {
            mapping.width = number(value, "width");
        } else if (key == "height") {
            mapping.height = number(value, "height");
        } else if (key == "y_offset") {
            mapping.y_offset = number(value, "y_offset");
        } else if (key == "viewport") {
            if (!value.is_array() || value.size() != 4) throw type_error("mapping field 'viewport' must be 4 numbers");
            for (int i = 0; i < 4; ++i) mapping.viewport[i] = number(value[i], "viewport");
        } else if (key == "x_coeff" || key == "y_coeff") {
            auto& target = key == "x_coeff" ? mapping.x_coeff : mapping.y_coeff;  // (언어/문법 설명) auto& target: 삼항 연산자로 두 멤버 중 하나에 대한 참조를 골라 같은 코드로 채운다. c_str() 은 std::string 의 C 문자열 포인터.
            if (value.is_null()) {
                target.reset();
            } else {
                if (!value.is_array() || value.size() < 3) throw type_error("mapping field '" + key + "' must be 3 numbers");
                target = std::array<double, 3>{number(value[0], key.c_str()), number(value[1], key.c_str()),
                                               number(value[2], key.c_str())};
            }
        } else if (key == "samples") {
            if (!value.is_array()) throw type_error("mapping field 'samples' must be a list");
            for (const auto& row : value) {
                if (!row.is_array() || row.size() < 4) throw type_error("mapping sample must be 4 numbers");
                mapping.samples.push_back({number(row[0], "samples"), number(row[1], "samples"),
                                           number(row[2], "samples"), number(row[3], "samples")});
            }
        } else if (key == "max_error") {
            if (value.is_null())
                mapping.max_error.reset();
            else
                mapping.max_error = number(value, "max_error");
        } else if (key == "method") {
            if (!value.is_string()) throw type_error("mapping field 'method' must be a string");
            mapping.method = value.get<std::string>();
        } else if (key == "offset_unit") {
            if (!value.is_string()) throw type_error("mapping field 'offset_unit' must be a string");
            mapping.offset_unit = value.get<std::string>();
        } else {
            throw type_error("ScreenMapping.__init__() got an unexpected keyword argument '" + key + "'");
        }
    }
    if (!mapping.samples.empty()) mapping.fit();
    return mapping;
}

}  // namespace pi::decide
