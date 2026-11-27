/*
 * [파일 개요: decide/corner_calibration.hpp]
 * (앱으로서 설명) "좌표 보정" 탭의 핵심 부품입니다. 자동 사냥이 몬스터를 정확히 누르려면 게임 좌표 → 화면 픽셀 변환
 *   계수(ScreenMapping)가 필요한데, 그 계수를 사용자의 실제 이동으로 측정합니다. 사용 절차:
 *   (1) 필드에서 "좌상단 기록하기"(begin) → (2) 게임 화면 좌상단 (240,0)을 직접 한 번 우클릭 → 캐릭터가 걸어감
 *   → (3) 도착하면 "이동 종료"(finish)로 출발·도착 게임 좌표 한 쌍을 기록 → 서로 다른 곳에서 3회 이상 반복
 *   → (4) "적용"(apply)이 배율을 추정해 ScreenMapping 을 맞춤.
 *   원리: 화면 중앙(960,540, 내 캐릭터)에서 (240,0)까지는 화면상 (-720,-540)만큼 떨어져 있습니다. 그 지점을 클릭해
 *   이동한 "게임 좌표 이동량"을 재면 "게임 1칸 = 화면 몇 px" 인지 알 수 있습니다.
 * (개발지식을 위한 설명) 버스를 모르는 순수 클래스입니다. DecisionEngine 이 StateChanged 를 받을 때마다 observe/tick 을
 *   불러 주고, 저장은 엔진이 SaveConfig 메시지로 저장 adapter 에 맡깁니다(이 클래스는 파일을 만지지 않음).
 *   그래서 버스·파일 없이 단위 테스트할 수 있습니다(tests/decide 의 보정 테스트).
 * (언어/문법 설명) 상태를 가진 class 이고, 진행 중 기록은 std::optional<Pending> 으로 "있음/없음"을 표현합니다.
 */
// "좌상단 이동" 기록을 모아 화면 매핑을 보정하는 부품입니다(버스를 모른다).
// 원본: legacy/pi_app/corner_calibration.py(CornerCalibration). 기록 파일(corner_records.json) 형식은 Python 판과 같다.
// 화면 기준: 내 캐릭터 (960,540), 레터박스를 뺀 게임 좌상단 (240,0). 시각은 epoch 초(패킷 캡처 시각과 같은 시계)다.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "decide/screen_mapping.hpp"  // (언어/문법 설명) 같은 계층(decide) 안의 헤더 include 는 허용된다. 다른 계층(state 등) 헤더는 계층 규칙상 금지.
#include "messages/state.hpp"

namespace pi::decide {

/*
 * (앱으로서 설명) 완료된 보정 기록 한 건 = 출발 게임 좌표와 도착 게임 좌표. corner_records.json 의 한 원소입니다.
 * (언어/문법 설명) 멤버 C 배열 double start[2] 에 기본값 {0, 0}. raw 는 파일에 있던 JSON 을 손대지 않고 보관해
 *   다시 저장할 때 모르는 필드까지 보존합니다(호환성).
 */
// CornerRecord 는 완료된 기록 한 건입니다.
// start·end 는 게임 좌표(파일에서 읽으면 실수일 수 있다), raw 는 저장·복원 때 그대로 쓰는 원본 JSON 이다.
struct CornerRecord {
    double start[2] = {0, 0};
    double end[2] = {0, 0};
    nlohmann::json raw;
};

/*
 * (앱으로서 설명) 좌표 보정이 알아야 하는 "방금 처리된 패킷" 정보만 뽑은 요약입니다. 사용자의 우클릭(C2S 이동 요청)을
 *   봤는지, 서버가 내 새 좌표(S2C)를 보냈는지 판단하는 데 씁니다.
 * (개발지식을 위한 설명) 계층 분리 때문에 판단 계층은 패킷 원본을 모르고, 상태 계층이 StateChanged.cause 에 실어 준
 *   요약만 받습니다. 필요한 최소 정보만 경계를 넘게 하는 것이 결합도를 낮춥니다.
 */
// CornerObservation 은 observe 에 넘기는 패킷 요약입니다(Python record 의 direction·kind·unix_s·dst).
// 판단 계층은 패킷 레코드를 직접 받지 않고 StateChanged.cause 로만 알기 때문에 필요한 값만 모은다.
struct CornerObservation {
    std::optional<msg::Direction> direction;
    std::string kind;
    double unix_s = 0;
    std::string dst;
};

/*
 * (앱으로서 설명) 좌표 보정 진행을 관리하는 상태 기계입니다. 상태는 둘: 대기(pending_ 없음) / 기록 중(pending_ 있음).
 *   기록 중에는 엔진이 자동 우클릭·수동 시퀀스를 막아(InputArbiter) 다른 입력이 이동을 오염시키지 않게 합니다.
 *   전투 시작·캐릭터 변경·캡처 중지 같은 오염 사건이 오면 진행 중 기록만 취소하고 완료 기록은 유지합니다.
 * (개발지식을 위한 설명) 사용자 입력 기반 캘리브레이션에서 중요한 것은 "나쁜 표본 거르기"입니다. apply 는
 *   중앙값(median)을 기준으로 25% 넘게 벗어난 기록이 있으면 통째로 거부하고, 사용자가 그 기록(벽에 막혀 덜 걸은 경우 등)을
 *   지우게 합니다. 평균은 이상치 하나에 끌려가지만 중앙값은 강건(robust)합니다.
 * (언어/문법 설명) 생성자 선언 CornerCalibration(); 는 정의가 .cpp 에 있습니다. message·records 는 public 멤버라 UI 뷰 생성 쪽이
 *   직접 읽습니다(단순함을 택한 설계).
 */
// CornerCalibration 은 진행 중 기록 한 건(pending)과 완료 기록 목록을 관리합니다.
// 사용자가 (240,0)을 우클릭하면 캐릭터가 화면 이동량 (-720,-540)에 해당하는 게임 좌표로 걷는다는 점을 이용해 배율을 추정한다.
class CornerCalibration {
public:
    // CornerCalibration 은 빈 기록 목록과 첫 안내 문구로 시작합니다.
    // 저장된 기록은 엔진이 ConfigLoaded 로 받아 load 로 채운다(파일을 직접 읽지 않는다).
    CornerCalibration();

    // active 는 기록 한 건이 진행 중인지입니다.
    // 진행 중에는 자동 우클릭·수동 시퀀스를 막아 기록 중 이동이 섞이지 않게 한다.
    bool active() const { return pending_.has_value(); }  // (언어/문법 설명) 클래스 안에서 본문까지 정의한 멤버 함수는 암시적으로 inline. has_value() 는 optional 이 값을 가졌는지.

    // begin 은 현재 내 좌표를 출발점으로 기록을 시작합니다. 거부 사유는 DecisionError.
    // 전투·대기 중이거나 내 좌표가 없으면 필드 좌표계 출발점을 정할 수 없어 거부한다.
    void begin(const msg::StateSnapshot& world, double now);

    // cancel 은 진행 중 기록만 버립니다(완료 기록은 유지).
    // 전투·맵 변경·캡처 중지처럼 이번 표본이 오염된 경우에 쓴다.
    void cancel(const std::string& message = "현재 기록 취소 · 저장된 기록은 유지됩니다.");  // (언어/문법 설명) 기본 인자로 한국어 문자열 리터럴. const std::string& 로 받아 복사를 피한다.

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
    void apply(ScreenMapping& mapping) const;  // (언어/문법 설명) ScreenMapping& : 비-const 참조로 받아 호출자의 mapping 객체를 직접 고친다(출력 인자).

    // records_json 은 저장할 기록 목록 JSON 입니다(corner_records.json).
    // 재실행 후에도 모은 기록을 다시 쓰려고 기록이 바뀔 때마다 저장한다.
    nlohmann::json records_json() const;

    // load 는 저장된 기록을 검사해 records 를 통째로 바꿉니다. 하나라도 틀리면 DecisionError 로 전부 거부한다.
    // 화면 기준((960,540)→(240,0))이 다른 기록으로 보정하면 클릭 위치가 틀어지기 때문이다.
    void load(const nlohmann::json& data);

    std::vector<CornerRecord> records;
    std::string message;
    std::vector<double> viewport{240, 0, 1680, 1080};  // (언어/문법 설명) 중괄호로 vector 를 원소 4개로 초기화(initializer_list 생성자).

    // Pending 은 진행 중인 기록 한 건입니다(Python pending dict).
    struct Pending {  // (언어/문법 설명) 클래스 안에 정의한 중첩 타입(nested struct). 바깥에서는 CornerCalibration::Pending 으로 부른다.
        int start[2] = {0, 0};
        int last[2] = {0, 0};
        double armed = 0;  // (앱으로서 설명) armed: 기록을 시작한 시각. 이보다 이른 이동 요청·좌표는 이번 기록과 무관하다.
        std::optional<double> clicked;
        double changed = 0;
        bool moved = false;
        std::optional<std::uint16_t> player;  // (언어/문법 설명) std::uint16_t: 16비트 부호 없는 정수(게임 객체 ID 크기). <cstdint> 가 다른 헤더를 통해 들어온다.
        double start_seen = 0;
        double last_seen = 0;
        int updates = 0;
    };
    // pending 은 진행 중 기록입니다(없으면 비어 있음).
    // 테스트·화면이 갱신 횟수·출발 좌표를 보되 고치지는 못하게 읽기 전용으로 연다.
    const std::optional<Pending>& pending() const { return pending_; }  // (언어/문법 설명) const 참조를 반환해 복사 없이 읽기만 허용한다(캡슐화). 호출자가 고칠 수 없다.

private:
    std::optional<Pending> pending_;  // (언어/문법 설명) private 멤버: 클래스 안에서만 바꿀 수 있다. 위의 pending() 이 읽기 창구.
};

}  // namespace pi::decide
