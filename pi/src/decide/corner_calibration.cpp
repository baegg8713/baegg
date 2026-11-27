/*
 * [파일 개요: decide/corner_calibration.cpp]
 * (앱으로서 설명) 좌표 보정 기록의 시작·관찰·종료·적용·저장/복원 구현입니다. 모든 사용자 오류는 DecisionError 로 던지고
 *   그 한국어 문구가 그대로 화면에 표시됩니다(엔진이 잡아서 CommandReply 로 UI 에 돌려줌).
 * (개발지식을 위한 설명) 핵심 수학은 apply 의 등각 투영 역산입니다(아래 apply 설명).
 */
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
std::optional<std::pair<int, int>> own_position(const msg::StateSnapshot& world) {  // (언어/문법 설명) std::pair<int,int>: 값 두 개 묶음(.first, .second). optional 로 감싸 "좌표 없음"을 표현.
    const auto* own = world.own();  // (언어/문법 설명) const auto* : 포인터 타입 추론. own() 이 내 캐릭터 엔티티 포인터(없으면 nullptr)를 돌려준다.
    if (!own || !own->x || !own->y) return std::nullopt;
    return std::make_pair(*own->x, *own->y);  // (언어/문법 설명) std::make_pair: 타입을 추론해 pair 를 만든다. 반환 시 optional 로 암시적 변환.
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
std::string tuple_text(const int values[2]) {  // (언어/문법 설명) 함수 인자 const int values[2] 는 실제로는 const int* 포인터로 전달된다(배열→포인터 decay).
    return "(" + std::to_string(values[0]) + ", " + std::to_string(values[1]) + ")";
}

}  // namespace

CornerCalibration::CornerCalibration() : message("좌상단 기록하기를 누른 뒤 (240,0)을 한 번 우클릭하세요.") {}  // (언어/문법 설명) 생성자 정의: ": message(...)" 멤버 초기화 리스트로 message 를 바로 초기화하고 본문 {} 은 비어 있다.

/*
 * (앱으로서 설명) "좌상단 기록하기" 버튼 처리. 이미 진행 중이거나, 내 좌표가 없거나, 전투/대기 중이면 거부합니다.
 *   통과하면 지금 내 게임 좌표를 출발점으로 저장하고 안내 문구를 바꿉니다.
 */
void CornerCalibration::begin(const msg::StateSnapshot& world, double now) {
    if (pending_) throw DecisionError("현재 이동 기록을 완료하거나 취소하세요.");
    const auto position = own_position(world);
    if (!position) throw DecisionError("캐릭터 좌표가 필요합니다.");
    if (world.battle || world.waiting_since) throw DecisionError("필드에서 기록하세요.");
    const auto* own = world.own();
    Pending pending;
    pending.start[0] = pending.last[0] = position->first;  // (언어/문법 설명) 연쇄 대입 a = b = c: 오른쪽부터 계산되어 두 변수에 같은 값이 들어간다. position->first 는 optional 안 pair 의 멤버.
    pending.start[1] = pending.last[1] = position->second;
    pending.armed = now;
    pending.changed = now;
    pending.player = world.player;
    pending.start_seen = pending.last_seen = own->seen;
    pending_ = pending;  // (언어/문법 설명) 지역 Pending 을 optional 멤버에 대입하면 optional 이 값을 갖게 된다(복사).
    message = "출발 좌표 (" + std::to_string(position->first) + "," + std::to_string(position->second) +
              ") 기록. 게임 좌상단 (240,0)을 한 번 우클릭하세요.";
}

void CornerCalibration::cancel(const std::string& text) {
    pending_.reset();
    message = text;
}

/*
 * (앱으로서 설명) 패킷 하나가 상태에 반영될 때마다 엔진이 부릅니다. 하는 일:
 *   (1) 내 우클릭 이동 요청(C2S client_movement_candidate)을 보면 클릭 시각을 기록,
 *   (2) 서버가 보낸 내 새 위치(S2C)이면서 seen 시각이 더 새로우면 갱신 횟수를 올리고 좌표가 바뀌었으면 last 를 갱신.
 * (개발지식을 위한 설명) "서버가 확인한 값만 믿는다": 클라이언트 요청이 아니라 서버 응답 좌표가 실제 위치입니다.
 *   seen 이 단조 증가할 때만 세는 것은 같은 패킷이 두 번 반영되거나 늦은 패킷이 섞이는 경우를 거르는 방법입니다.
 */
void CornerCalibration::observe(const CornerObservation& record, const msg::StateSnapshot& world, double now) {
    if (!pending_) return;
    auto& pending = *pending_;  // (언어/문법 설명) auto& pending = *pending_: optional 안의 값에 대한 참조. 이걸 고치면 pending_ 안의 값이 바뀐다.
    const auto position = own_position(world);
    if (!position) return;
    if (world.player != pending.player) {
        cancel("캐릭터 변경으로 현재 기록 취소");
        return;
    }
    if (record.kind == "client_movement_candidate" && record.direction == msg::Direction::C2S) {  // (언어/문법 설명) enum class 값 비교(msg::Direction::C2S). optional<Direction> 과 값을 == 로 바로 비교할 수 있다.
        // 기록 시작 전에 보낸 이동 요청이나 다른 서버로 간 패킷은 이번 클릭이 아니다.
        if (record.dst != world.server_ip || record.unix_s < pending.armed) return;
        pending.clicked = record.unix_s;
    }
    // 서버가 보낸 내 위치(S2C)가 기준이다. seen 이 마지막으로 본 값보다 커야 새 좌표로 센다.
    const double seen = world.own()->seen;
    if (record.direction == msg::Direction::S2C && seen >= pending.armed && seen > pending.last_seen) {
        pending.last_seen = seen;
        pending.updates += 1;  // (언어/문법 설명) += 1: 1 증가(복합 대입 연산자).
        if (position->first != pending.last[0] || position->second != pending.last[1]) {
            pending.last[0] = position->first;
            pending.last[1] = position->second;
            pending.changed = now;
            pending.moved = true;
        }
    }
}

/*
 * (앱으로서 설명) Tick(10ms)마다 불려 진행 중 기록의 안내 문구(현재 좌표, 수신 횟수, 마지막 수신 후 경과 시간)를 갱신하고,
 *   전투·캐릭터 변경이면 기록을 취소합니다. 도착은 자동으로 판정하지 않고 사용자가 "이동 종료"를 누릅니다.
 */
bool CornerCalibration::tick(const msg::StateSnapshot& world, double now) {
    if (!pending_) return false;
    if (world.battle || world.waiting_since) {
        cancel("전투 신호로 현재 기록 취소 · 기존 기록 유지");
        return false;
    }
    const auto& pending = *pending_;
    const std::string player = py_str_int(pending.player ? std::optional<long long>(*pending.player) : std::nullopt);  // (언어/문법 설명) 삼항 연산자에서 한쪽은 optional<long long>, 다른 쪽은 nullopt 라 타입을 맞추려고 명시적으로 optional 을 만든다.
    const auto position = own_position(world);
    if (world.player != pending.player) {
        cancel("캐릭터 변경으로 현재 기록 취소");
    } else if (!position) {
        message = "내 객체 " + player + "의 좌표를 찾지 못했습니다. 이동 종료로 저장할 수 없습니다.";
    } else {
        const double age = std::max(0.0, now - world.own()->seen);  // (언어/문법 설명) std::max(0.0, x): 음수(미래 시각)를 0 으로 막는다. 두 인자 타입이 같아야 해서 0 이 아니라 0.0.
        message = "내 ID " + player + " · 출발 " + tuple_text(pending.start) + " → 현재 (" +
                  std::to_string(position->first) + "," + std::to_string(position->second) + ") · 내 좌표 수신 " +
                  std::to_string(pending.updates) + "회 · 마지막 좌표 " + py_fixed(age, 1) + "초 전" +
                  (pending.moved ? " · 도착했다면 이동 종료를 누르세요." : " · 출발 후 내 좌표 변화가 수신되지 않았습니다.");
    }
    return false;
}

/*
 * (앱으로서 설명) "이동 종료" 버튼 처리. 검사 순서: 진행 중 기록 있음 → 같은 캐릭터 → 필드 상태 → 내 좌표 있음
 *   → 기록 시작 후 새 좌표 수신 → 실제로 이동함. 통과하면 CornerRecord 를 만들어 records 에 추가하고 기록을 끝냅니다.
 *   raw JSON 에는 화면 기준(960,540 → 240,0)도 남겨, 나중에 기준이 바뀌면 옛 기록을 알아보고 거부할 수 있게 합니다.
 */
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
    record.raw = nlohmann::json::object();  // (언어/문법 설명) json::object(): 빈 JSON 객체 {} 를 만든다.
    record.raw["start"] = {pending.start[0], pending.start[1]};  // (언어/문법 설명) 중괄호 목록을 JSON 에 대입하면 배열 [a, b] 가 된다.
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

/*
 * (앱으로서 설명) 모은 기록(3개 이상)으로 화면 배율을 추정하고 ScreenMapping 을 맞춥니다("적용" 버튼).
 * (개발지식을 위한 설명) 등각(isometric) 투영 모델: 게임 좌표 x 가 1 늘면 화면에서 (+sx, +sy), y 가 1 늘면 (-sx, +sy) 만큼
 *   움직입니다(마름모 타일). 따라서 이동량 (dx, dy) 의 화면 이동은 (sx·(dx-dy), sy·(dx+dy)) = (sx·u, sy·v).
 *   클릭 지점까지의 화면 이동은 (-720, -540) 이므로 sx = -720/u, sy = -540/v 를 기록마다 구합니다.
 *   그다음 (1) 각 배율의 중앙값을 대표값으로 삼고 (2) 중앙값에서 25% 넘게 벗어난 기록이 있으면 거부(이상치 검출)
 *   (3) 대표 배율로 "합성 기준점" 3개 - 원점, x+1, y+1 의 화면 위치 - 를 만들어 ScreenMapping::fit 에 넘깁니다.
 *   이렇게 하면 실제 측정 대신 모델로 만든 깨끗한 점으로 아핀 계수를 얻습니다.
 */
void CornerCalibration::apply(ScreenMapping& mapping) const {
    if (pending_) throw DecisionError("현재 이동 기록을 완료하거나 취소하세요.");
    if (records.size() < 3) throw DecisionError("서로 다른 출발 위치에서 이동 기록을 3개 이상 수집하세요.");
    std::vector<double> xs, ys;
    for (const auto& record : records) {
        const double dx = record.end[0] - record.start[0];
        const double dy = record.end[1] - record.start[1];
        const double u = dx - dy, v = dx + dy;  // (언어/문법 설명) const double u = ..., v = ...; 한 선언문에 두 상수.
        if (std::fabs(u) < 1 || std::fabs(v) < 1)
            throw DecisionError("이동량이 부족한 기록이 있습니다. 해당 기록을 삭제하세요.");
        const double sx = -720 / u, sy = -540 / v;
        for (double s : {sx, sy})  // (언어/문법 설명) for (double s : {sx, sy}): 중괄호 목록(std::initializer_list)을 바로 순회한다.
            if (!(std::isfinite(s) && 0 < std::fabs(s) && std::fabs(s) < 1000))
                throw DecisionError("좌상단 방향과 맞지 않는 기록이 있습니다. 해당 기록을 삭제하세요.");
        xs.push_back(sx);
        ys.push_back(sy);
    }
    const double sx = py_median(xs), sy = py_median(ys);
    if (std::fabs(sx) < 1e-9 || std::fabs(sy) < 1e-9)
        throw DecisionError("기록들의 이동 방향이 서로 반대입니다. 잘못된 기록을 삭제하세요.");
    for (std::size_t i = 0; i < xs.size(); ++i)
        if (std::fabs(xs[i] - sx) / std::fabs(sx) > .25 || std::fabs(ys[i] - sy) / std::fabs(sy) > .25)  // (언어/문법 설명) .25 는 0.25 의 축약 표기.
            throw DecisionError("기록별 이동량 차이가 큽니다. 벽/맵 경계에 막힌 기록을 삭제하세요.");
    mapping.samples = {{0, 0, 960, 540}, {1, 0, 960 + sx, 540 + sy}, {0, 1, 960 - sx, 540 + sy}};  // (앱으로서 설명) 합성 기준점 [게임 dx, 게임 dy, 화면 x, 화면 y]: 원점=(960,540), 게임 x+1, 게임 y+1.
    for (int i = 0; i < 4; ++i) mapping.viewport[i] = viewport[static_cast<std::size_t>(i)];  // (언어/문법 설명) static_cast<std::size_t>(i): int 인덱스를 vector 인덱스 타입으로 명시 변환(부호 비교 경고 방지).
    mapping.fit();
    mapping.method = "corner_estimate";
}

nlohmann::json CornerCalibration::records_json() const {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& record : records) out.push_back(record.raw);
    return out;
}

/*
 * (앱으로서 설명) corner_records.json 을 읽어 기록 목록을 통째로 바꿉니다. 하나라도 형식이 틀리거나 화면 기준이 다르면
 *   전체를 거부합니다(일부만 받아들이면 섞인 기준으로 보정될 수 있음).
 * (개발지식을 위한 설명) 원자성(all-or-nothing): 지역 변수 loaded 에 다 모은 뒤 마지막에 한 번 records 에 대입해,
 *   중간에 예외가 나도 기존 records 가 반쯤 바뀐 상태로 남지 않습니다.
 */
void CornerCalibration::load(const nlohmann::json& data) {
    if (!data.is_array()) throw DecisionError("이동 기록 파일 형식 오류");
    std::vector<CornerRecord> loaded;
    for (const auto& item : data) {
        if (!item.is_object()) throw DecisionError("list indices must be integers or slices, not str");
        CornerRecord record;
        for (const char* key : {"start", "end"}) {  // (언어/문법 설명) const char* 두 개를 담은 중괄호 목록을 순회. contains(key) 는 JSON 객체에 키가 있는지.
            if (!item.contains(key)) throw DecisionError(std::string("'") + key + "'");
            const auto& values = item[key];
            bool ok = values.is_array() && values.size() == 2;
            if (ok)
                for (const auto& v : values)
                    if (!v.is_number() || !std::isfinite(v.get<double>())) ok = false;
            if (!ok) throw DecisionError("이동 기록 좌표 형식 오류");
            double* target = std::string(key) == "start" ? record.start : record.end;  // (언어/문법 설명) double* target: 삼항 연산자로 두 멤버 배열 중 하나의 첫 원소 포인터를 고른다(배열은 포인터로 decay).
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
