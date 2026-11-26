// 좌상단 이동 보정 구현입니다(corner_calibration.hpp 설명 참고).
#include "decide/corner_calibration.hpp"

#include <algorithm>
#include <cmath>

#include "decide/errors.hpp"
#include "decide/pyfmt.hpp"

namespace pi::decide {

namespace {

// own_position 은 상태에서 내 캐릭터 좌표를 꺼냅니다(없으면 비어 있음).
// Python 의 "own 이 없거나 x·y 가 None" 검사를 한 곳으로 모은다.
std::optional<std::pair<int, int>> own_position(const msg::StateSnapshot& world) {
    const auto* own = world.own();
    if (!own || !own->x || !own->y) return std::nullopt;
    return std::make_pair(*own->x, *own->y);
}

// screen_matches 는 JSON 값이 정수 두 개 [a, b] 와 수치로 같은지 봅니다(Python 리스트 == 비교).
// 기록의 화면 기준이 지금 설정과 같은지 확인하는 데 쓴다. 960 과 960.0 은 같다고 본다(Python 과 같다).
bool screen_matches(const nlohmann::json& value, double a, double b) {
    if (!value.is_array() || value.size() != 2) return false;
    for (const auto& v : value)
        if (!v.is_number()) return false;
    return value[0].get<double>() == a && value[1].get<double>() == b;
}

// tuple_text 는 정수 두 개를 Python 튜플 str() 처럼 씁니다("(100, 100)").
// 안내 문구의 출발 좌표를 Python 판과 같은 글자로 보이게 한다.
std::string tuple_text(const int values[2]) {
    return "(" + std::to_string(values[0]) + ", " + std::to_string(values[1]) + ")";
}

}  // namespace

CornerCalibration::CornerCalibration() : message("좌상단 기록하기를 누른 뒤 (240,0)을 한 번 우클릭하세요.") {}

void CornerCalibration::begin(const msg::StateSnapshot& world, double now) {
    if (pending_) throw DecisionError("현재 이동 기록을 완료하거나 취소하세요.");
    const auto position = own_position(world);
    if (!position) throw DecisionError("캐릭터 좌표가 필요합니다.");
    if (world.battle || world.waiting_since) throw DecisionError("필드에서 기록하세요.");
    const auto* own = world.own();
    Pending pending;
    pending.start[0] = pending.last[0] = position->first;
    pending.start[1] = pending.last[1] = position->second;
    pending.armed = now;
    pending.changed = now;
    pending.player = world.player;
    pending.start_seen = pending.last_seen = own->seen;
    pending_ = pending;
    message = "출발 좌표 (" + std::to_string(position->first) + "," + std::to_string(position->second) +
              ") 기록. 게임 좌상단 (240,0)을 한 번 우클릭하세요.";
}

void CornerCalibration::cancel(const std::string& text) {
    pending_.reset();
    message = text;
}

void CornerCalibration::observe(const CornerObservation& record, const msg::StateSnapshot& world, double now) {
    if (!pending_) return;
    auto& pending = *pending_;
    const auto position = own_position(world);
    if (!position) return;
    if (world.player != pending.player) {
        cancel("캐릭터 변경으로 현재 기록 취소");
        return;
    }
    if (record.kind == "client_movement_candidate" && record.direction == msg::Direction::C2S) {
        // 기록 시작 전에 보낸 이동 요청이나 다른 서버로 간 패킷은 이번 클릭이 아니다.
        if (record.dst != world.server_ip || record.unix_s < pending.armed) return;
        pending.clicked = record.unix_s;
    }
    // 서버가 보낸 내 위치(S2C)가 기준이다. seen 이 마지막으로 본 값보다 커야 새 좌표로 센다.
    const double seen = world.own()->seen;
    if (record.direction == msg::Direction::S2C && seen >= pending.armed && seen > pending.last_seen) {
        pending.last_seen = seen;
        pending.updates += 1;
        if (position->first != pending.last[0] || position->second != pending.last[1]) {
            pending.last[0] = position->first;
            pending.last[1] = position->second;
            pending.changed = now;
            pending.moved = true;
        }
    }
}

bool CornerCalibration::tick(const msg::StateSnapshot& world, double now) {
    if (!pending_) return false;
    if (world.battle || world.waiting_since) {
        cancel("전투 신호로 현재 기록 취소 · 기존 기록 유지");
        return false;
    }
    const auto& pending = *pending_;
    const std::string player = py_str_int(pending.player ? std::optional<long long>(*pending.player) : std::nullopt);
    const auto position = own_position(world);
    if (world.player != pending.player) {
        cancel("캐릭터 변경으로 현재 기록 취소");
    } else if (!position) {
        message = "내 객체 " + player + "의 좌표를 찾지 못했습니다. 이동 종료로 저장할 수 없습니다.";
    } else {
        const double age = std::max(0.0, now - world.own()->seen);
        message = "내 ID " + player + " · 출발 " + tuple_text(pending.start) + " → 현재 (" +
                  std::to_string(position->first) + "," + std::to_string(position->second) + ") · 내 좌표 수신 " +
                  std::to_string(pending.updates) + "회 · 마지막 좌표 " + py_fixed(age, 1) + "초 전" +
                  (pending.moved ? " · 도착했다면 이동 종료를 누르세요." : " · 출발 후 내 좌표 변화가 수신되지 않았습니다.");
    }
    return false;
}

bool CornerCalibration::finish(const msg::StateSnapshot& world, double now) {
    if (!pending_) throw DecisionError("좌상단 기록하기를 먼저 누르세요.");
    const auto& pending = *pending_;
    if (world.player != pending.player) throw DecisionError("기록 시작 때와 캐릭터가 다릅니다. 현재 기록을 취소하세요.");
    if (world.battle || world.waiting_since) throw DecisionError("전투 상태에서는 이동 기록을 종료할 수 없습니다.");
    const auto position = own_position(world);
    if (!position)
        throw DecisionError("내 객체 ID " +
                            py_str_int(world.player ? std::optional<long long>(*world.player) : std::nullopt) +
                            "의 좌표를 찾지 못했습니다.");
    const double seen = world.own()->seen;
    if (seen < pending.armed || seen <= pending.start_seen)
        throw DecisionError("기록 시작 후 내 좌표가 새로 수신되지 않았습니다. 다른 객체 좌표로 대신 저장하지 않습니다.");
    if (position->first == pending.start[0] && position->second == pending.start[1])
        throw DecisionError("출발 좌표와 종료 좌표가 같습니다. 실제 이동 좌표가 수신됐는지 확인하세요.");
    CornerRecord record;
    record.start[0] = pending.start[0];
    record.start[1] = pending.start[1];
    record.end[0] = position->first;
    record.end[1] = position->second;
    record.raw = nlohmann::json::object();
    record.raw["start"] = {pending.start[0], pending.start[1]};
    record.raw["end"] = {position->first, position->second};
    record.raw["screen_start"] = {960, 540};
    record.raw["screen_target"] = {240, 0};
    record.raw["recorded_at"] = now;
    record.raw["end_seen"] = seen;
    record.raw["finish_source"] = "manual";
    records.push_back(record);
    pending_.reset();
    message = std::to_string(records.size()) + "개 저장됨. 원하는 위치로 이동한 뒤 기록하기를 다시 누르세요.";
    return true;
}

void CornerCalibration::apply(ScreenMapping& mapping) const {
    if (pending_) throw DecisionError("현재 이동 기록을 완료하거나 취소하세요.");
    if (records.size() < 3) throw DecisionError("서로 다른 출발 위치에서 이동 기록을 3개 이상 수집하세요.");
    std::vector<double> xs, ys;
    for (const auto& record : records) {
        const double dx = record.end[0] - record.start[0];
        const double dy = record.end[1] - record.start[1];
        const double u = dx - dy, v = dx + dy;
        if (std::fabs(u) < 1 || std::fabs(v) < 1)
            throw DecisionError("이동량이 부족한 기록이 있습니다. 해당 기록을 삭제하세요.");
        const double sx = -720 / u, sy = -540 / v;
        for (double s : {sx, sy})
            if (!(std::isfinite(s) && 0 < std::fabs(s) && std::fabs(s) < 1000))
                throw DecisionError("좌상단 방향과 맞지 않는 기록이 있습니다. 해당 기록을 삭제하세요.");
        xs.push_back(sx);
        ys.push_back(sy);
    }
    const double sx = py_median(xs), sy = py_median(ys);
    if (std::fabs(sx) < 1e-9 || std::fabs(sy) < 1e-9)
        throw DecisionError("기록들의 이동 방향이 서로 반대입니다. 잘못된 기록을 삭제하세요.");
    for (std::size_t i = 0; i < xs.size(); ++i)
        if (std::fabs(xs[i] - sx) / std::fabs(sx) > .25 || std::fabs(ys[i] - sy) / std::fabs(sy) > .25)
            throw DecisionError("기록별 이동량 차이가 큽니다. 벽/맵 경계에 막힌 기록을 삭제하세요.");
    mapping.samples = {{0, 0, 960, 540}, {1, 0, 960 + sx, 540 + sy}, {0, 1, 960 - sx, 540 + sy}};
    for (int i = 0; i < 4; ++i) mapping.viewport[i] = viewport[static_cast<std::size_t>(i)];
    mapping.fit();
    mapping.method = "corner_estimate";
}

nlohmann::json CornerCalibration::records_json() const {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& record : records) out.push_back(record.raw);
    return out;
}

void CornerCalibration::load(const nlohmann::json& data) {
    if (!data.is_array()) throw DecisionError("이동 기록 파일 형식 오류");
    std::vector<CornerRecord> loaded;
    for (const auto& item : data) {
        if (!item.is_object()) throw DecisionError("list indices must be integers or slices, not str");
        CornerRecord record;
        for (const char* key : {"start", "end"}) {
            if (!item.contains(key)) throw DecisionError(std::string("'") + key + "'");
            const auto& values = item[key];
            bool ok = values.is_array() && values.size() == 2;
            if (ok)
                for (const auto& v : values)
                    if (!v.is_number() || !std::isfinite(v.get<double>())) ok = false;
            if (!ok) throw DecisionError("이동 기록 좌표 형식 오류");
            double* target = std::string(key) == "start" ? record.start : record.end;
            target[0] = values[0].get<double>();
            target[1] = values[1].get<double>();
        }
        const auto screen_start = item.contains("screen_start") ? item["screen_start"] : nlohmann::json();
        const auto screen_target = item.contains("screen_target") ? item["screen_target"] : nlohmann::json();
        if (!screen_matches(screen_start, 960, 540) || !screen_matches(screen_target, 240, 0))
            throw DecisionError("기록의 화면 좌표가 현재 설정과 다릅니다.");
        record.raw = item;
        loaded.push_back(record);
    }
    records = loaded;
}

}  // namespace pi::decide
