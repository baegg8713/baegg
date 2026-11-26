// "좌상단 이동" 기록을 모아 화면 매핑을 보정하는 부품입니다(버스를 모른다).
// 원본: legacy/pi_app/corner_calibration.py(CornerCalibration). 기록 파일(corner_records.json) 형식은 Python 판과 같다.
// 화면 기준: 내 캐릭터 (960,540), 레터박스를 뺀 게임 좌상단 (240,0). 시각은 epoch 초(패킷 캡처 시각과 같은 시계)다.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "decide/screen_mapping.hpp"
#include "messages/state.hpp"

namespace pi::decide {

// CornerRecord 는 완료된 기록 한 건입니다.
// start·end 는 게임 좌표(파일에서 읽으면 실수일 수 있다), raw 는 저장·복원 때 그대로 쓰는 원본 JSON 이다.
struct CornerRecord {
    double start[2] = {0, 0};
    double end[2] = {0, 0};
    nlohmann::json raw;
};

// CornerObservation 은 observe 에 넘기는 패킷 요약입니다(Python record 의 direction·kind·unix_s·dst).
// 판단 계층은 패킷 레코드를 직접 받지 않고 StateChanged.cause 로만 알기 때문에 필요한 값만 모은다.
struct CornerObservation {
    std::optional<msg::Direction> direction;
    std::string kind;
    double unix_s = 0;
    std::string dst;
};

// CornerCalibration 은 진행 중 기록 한 건(pending)과 완료 기록 목록을 관리합니다.
// 사용자가 (240,0)을 우클릭하면 캐릭터가 화면 이동량 (-720,-540)에 해당하는 게임 좌표로 걷는다는 점을 이용해 배율을 추정한다.
class CornerCalibration {
public:
    // CornerCalibration 은 빈 기록 목록과 첫 안내 문구로 시작합니다.
    // 저장된 기록은 엔진이 ConfigLoaded 로 받아 load 로 채운다(파일을 직접 읽지 않는다).
    CornerCalibration();

    // active 는 기록 한 건이 진행 중인지입니다.
    // 진행 중에는 자동 우클릭·수동 시퀀스를 막아 기록 중 이동이 섞이지 않게 한다.
    bool active() const { return pending_.has_value(); }

    // begin 은 현재 내 좌표를 출발점으로 기록을 시작합니다. 거부 사유는 DecisionError.
    // 전투·대기 중이거나 내 좌표가 없으면 필드 좌표계 출발점을 정할 수 없어 거부한다.
    void begin(const msg::StateSnapshot& world, double now);

    // cancel 은 진행 중 기록만 버립니다(완료 기록은 유지).
    // 전투·맵 변경·캡처 중지처럼 이번 표본이 오염된 경우에 쓴다.
    void cancel(const std::string& message = "현재 기록 취소 · 저장된 기록은 유지됩니다.");

    // observe 는 패킷 하나가 반영된 상태를 보고 진행 중 기록의 마지막 내 좌표·갱신 횟수를 갱신합니다.
    // world 는 그 패킷을 이미 반영한 상태여야 한다(Python 은 state.apply 뒤에 불렀다).
    void observe(const CornerObservation& record, const msg::StateSnapshot& world, double now);

    // tick 은 진행 중 기록의 안내 문구를 갱신하고, 전투·캐릭터 변경이면 기록을 취소합니다.
    // 도착 자동 판정은 하지 않는다(사용자가 "이동 종료"를 누른다). 반환은 항상 false.
    bool tick(const msg::StateSnapshot& world, double now);

    // finish 는 현재 내 좌표를 종료점으로 기록 한 건을 완료합니다. 거부 사유는 DecisionError.
    // 같은 캐릭터가 시작 후 새로 받은 좌표만 쓰고 다른 객체 좌표로 대신하지 않는다.
    bool finish(const msg::StateSnapshot& world, double now);

    // apply 는 완료 기록들로 등각 투영 배율을 추정해 mapping 을 맞춥니다. 실패는 DecisionError.
    // 회차별 배율의 중앙값에서 25% 넘게 벗어난 회차가 있으면 벽·맵 경계에 막힌 기록으로 보고 거부한다.
    void apply(ScreenMapping& mapping) const;

    // records_json 은 저장할 기록 목록 JSON 입니다(corner_records.json).
    // 재실행 후에도 모은 기록을 다시 쓰려고 기록이 바뀔 때마다 저장한다.
    nlohmann::json records_json() const;

    // load 는 저장된 기록을 검사해 records 를 통째로 바꿉니다. 하나라도 틀리면 DecisionError 로 전부 거부한다.
    // 화면 기준((960,540)→(240,0))이 다른 기록으로 보정하면 클릭 위치가 틀어지기 때문이다.
    void load(const nlohmann::json& data);

    std::vector<CornerRecord> records;
    std::string message;
    std::vector<double> viewport{240, 0, 1680, 1080};

    // Pending 은 진행 중인 기록 한 건입니다(Python pending dict).
    struct Pending {
        int start[2] = {0, 0};
        int last[2] = {0, 0};
        double armed = 0;
        std::optional<double> clicked;
        double changed = 0;
        bool moved = false;
        std::optional<std::uint16_t> player;
        double start_seen = 0;
        double last_seen = 0;
        int updates = 0;
    };
    // pending 은 진행 중 기록입니다(없으면 비어 있음).
    // 테스트·화면이 갱신 횟수·출발 좌표를 보되 고치지는 못하게 읽기 전용으로 연다.
    const std::optional<Pending>& pending() const { return pending_; }

private:
    std::optional<Pending> pending_;
};

}  // namespace pi::decide
