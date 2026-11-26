// 화면 매핑 구현입니다(screen_mapping.hpp 설명 참고).
#include "decide/screen_mapping.hpp"

#include <cmath>

#include "decide/errors.hpp"
#include "decide/pyfmt.hpp"

namespace pi::decide {

namespace {

// solve 는 3×3 연립방정식을 부분 피벗 가우스-조르당으로 풉니다(mapping.solve).
// numpy 없이 정규방정식을 풀던 Python 구현과 같은 순서로 계산해 같은 계수를 얻으려고 옮겼다.
std::array<double, 3> solve(std::array<std::array<double, 3>, 3> matrix, std::array<double, 3> values) {
    std::array<std::array<double, 4>, 3> rows{};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) rows[r][c] = matrix[r][c];
        rows[r][3] = values[r];
    }
    for (int col = 0; col < 3; ++col) {
        // Python max(range(col,3), key=abs) 는 같은 값이면 앞 행을 고른다.
        int pivot = col;
        for (int r = col + 1; r < 3; ++r)
            if (std::fabs(rows[r][col]) > std::fabs(rows[pivot][col])) pivot = r;
        std::swap(rows[col], rows[pivot]);
        const double divisor = rows[col][col];
        if (std::fabs(divisor) < 1e-9) throw DecisionError("기준점이 일직선입니다. 서로 다른 방향에서 3개 이상 지정하세요.");
        for (auto& v : rows[col]) v = v / divisor;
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
    if (std::isfinite(value) && value == std::floor(value) && std::fabs(value) < 9e15)
        return static_cast<long long>(value);
    return value;
}

// type_error 는 Python dataclass 생성자 오류와 비슷한 문구의 DecisionError 를 만듭니다.
// 설정 파일이 깨졌을 때 로그 문구가 Python 판과 비슷하게 보이도록 둡니다.
DecisionError type_error(const std::string& detail) { return DecisionError(detail); }

// number 는 설정 값이 숫자인지 확인해 double 로 꺼냅니다.
// 깨진 mapping.json 을 조용히 0 으로 읽지 않고 읽기 실패 로그로 드러내려고 둡니다.
double number(const nlohmann::json& value, const char* key) {
    if (!value.is_number()) throw type_error(std::string("mapping field '") + key + "' must be a number");
    return value.get<double>();
}

}  // namespace

void ScreenMapping::fit() {
    x_coeff.reset();
    y_coeff.reset();
    if (samples.size() < 3) throw DecisionError("기준점이 3개 이상 필요합니다.");
    std::vector<std::array<double, 3>> vectors;
    for (const auto& s : samples) vectors.push_back({s[0], s[1], 1});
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
    const auto cx = solve(normal, bx);
    const auto cy = solve(normal, by);
    for (double c : cx)
        if (!std::isfinite(c)) throw DecisionError("유효하지 않은 기준점입니다.");
    for (double c : cy)
        if (!std::isfinite(c)) throw DecisionError("유효하지 않은 기준점입니다.");
    x_coeff = cx;
    y_coeff = cy;
    double worst = 0;
    bool first = true;
    for (std::size_t k = 0; k < samples.size(); ++k) {
        const auto& v = vectors[k];
        const double ex = py_sum({cx[0] * v[0], cx[1] * v[1], cx[2] * v[2]}) - samples[k][2];
        const double ey = py_sum({cy[0] * v[0], cy[1] * v[1], cy[2] * v[2]}) - samples[k][3];
        const double error = py_hypot(ex, ey);
        if (first || error > worst) worst = error;
        first = false;
    }
    max_error = worst;
}

msg::PointI ScreenMapping::project(double px, double py, double mx, double my, bool check_bounds) const {
    if (!x_coeff || !y_coeff) throw DecisionError("좌표 보정을 먼저 완료하세요.");
    const double dx = mx - px, dy = my - py;
    const int x = py_round_int(width / 2 + (*x_coeff)[0] * dx + (*x_coeff)[1] * dy);
    const int y = py_round_int(height / 2 + (*y_coeff)[0] * dx + (*y_coeff)[1] * dy);
    if (check_bounds) check_point(x, y);
    return {x, y};
}

void ScreenMapping::check_point(int x, int y) const {
    const auto [left, top, right, bottom] = viewport;
    if (!(0 <= x && x < width && 0 <= y && y < height && left <= x && x < right && top <= y && y < bottom))
        throw DecisionError("게임 화면 밖의 대상입니다.");
}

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
    nlohmann::ordered_json out;
    out["width"] = number_json(width);
    out["height"] = number_json(height);
    out["y_offset"] = y_offset;
    out["viewport"] = nlohmann::ordered_json::array();
    for (double v : viewport) out["viewport"].push_back(number_json(v));
    auto coeff = [](const std::optional<std::array<double, 3>>& c) {
        if (!c) return nlohmann::ordered_json();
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
    out["max_error"] = max_error ? nlohmann::ordered_json(*max_error) : nlohmann::ordered_json();
    out["method"] = method;
    out["offset_unit"] = offset_unit;
    return out;
}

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
            auto& target = key == "x_coeff" ? mapping.x_coeff : mapping.y_coeff;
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
