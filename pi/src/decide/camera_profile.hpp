// 패턴별 카메라 이동 시간 표입니다(new_battel_logic.md §7, camera_profiles.json).
// 배치마다 첫 대상 쪽으로 옮길 방향키 시간은 거의 같으므로, 성공한 이동을 기억해 다음 전투의 첫 이동을 한 번에 보낸다(feedforward).
// 키는 (내 방향, 대상 방향, 공격 순번 0~2)이고, 값은 가로·세로 화살표와 누를 시간(ms)이다. 학습은 EWMA 다.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace pi::decide {

// ProfileKey 는 이동 시간 표의 한 칸을 가리키는 (내 방향, 대상 방향, 공격 순번)입니다.
// 몬스터가 다가오는 동안 첫·둘째 공격 시점의 위치가 달라서 순번까지 나눈다(§7-1).
struct ProfileKey {
    int me = 0;
    int target = 0;
    int order = 0;
    bool operator==(const ProfileKey&) const = default;
};

// CameraProfile 은 한 칸의 이동 시간과 통계입니다.
// 화살표는 축마다 하나('left'·'right' / 'up'·'down', 빈 문자열이면 그 축은 누르지 않음)이고 ms 는 0 이상이다.
struct CameraProfile {
    std::string h_arrow;
    long long h_ms = 0;
    std::string v_arrow;
    long long v_ms = 0;
    int samples = 0;        // 학습에 쓴 표본 수(사용자가 직접 저장한 값은 1 로 센다)
    int success = 0;        // 이 칸의 이동만으로 대상이 보인 횟수
    int failure = 0;        // 이 칸의 이동 뒤 추가 이동이 필요했던 횟수
    int extra_moves = 0;    // 추가 이동 합계(평균 추가 이동 = extra_moves / (success + failure))
};

// ProfileSample 은 한 번의 공격에서 거둔 학습 재료입니다(BattleCamera 가 만들고 엔진이 표에 반영한다).
// 표의 저장은 판단 계층 밖(저장 adapter)에서 하므로 계획은 표본만 남기고 엔진이 반영·저장한다.
struct ProfileSample {
    ProfileKey key;
    std::optional<long long> h_signed_ms;  // 오른쪽이 + (재지 못한 축은 비어 있음)
    std::optional<long long> v_signed_ms;  // 아래쪽이 +
    bool used_profile = false;             // 이 대상의 첫 이동에 표 값을 썼는지
    int extra_moves = 0;                   // 첫 이동 뒤 더 보낸 이동 수
};

// CameraProfiles 는 이동 시간 표 전체입니다(camera_profiles.json 과 1:1).
// 화면에서 고친 값과 학습한 값을 같은 표로 다뤄, 사용자가 맞춘 값에서 학습이 이어지게 한다.
class CameraProfiles {
public:
    // find 는 한 칸을 찾습니다(없으면 nullptr).
    // 아직 배우지 않은 배치는 기존 미니맵 기반 이동으로 돌아가게 한다.
    const CameraProfile* find(const ProfileKey& key) const;

    // learn 은 표본 하나를 EWMA(학습률 alpha)로 반영합니다. 처음 보는 칸은 표본 값을 그대로 쓴다.
    // 한 번 튄 표본이 표를 크게 흔들지 않게 새 값의 비중을 alpha 로 제한한다(§7-2).
    void learn(const ProfileSample& sample, double alpha);

    // put 은 화면에서 고친 한 칸의 화살표·시간을 덮어씁니다(통계는 유지, 표본이 0 이면 1 로).
    // 사용자가 직접 맞춘 값을 다음 전투부터 바로 쓰게 한다.
    void put(const ProfileKey& key, const CameraProfile& value);

    // erase 는 한 칸을, clear 는 표 전체를 지웁니다.
    // 사냥터가 바뀌어 이전 학습이 맞지 않을 때 다시 배우게 한다.
    void erase(const ProfileKey& key);
    void clear() { entries_.clear(); }

    // to_json·from_json 은 파일 형식 {"profiles": [{me, target, order, h_arrow, h_ms, v_arrow, v_ms, samples, success, failure, extra_moves}]} 입니다.
    // from_json 은 형식이 틀린 칸만 건너뛰어, 파일 일부가 깨져도 나머지 학습을 잃지 않게 한다.
    nlohmann::json to_json() const;
    static CameraProfiles from_json(const nlohmann::json& data);

    // signed_ms 는 화살표 이름과 시간을 부호 있는 시간(오른쪽·아래 +)으로 바꿉니다.
    // EWMA 를 축마다 부호 있는 값으로 해야 방향이 바뀐 표본도 평균에 자연스럽게 섞인다.
    static long long signed_ms(const std::string& arrow, long long ms);

    // entries 는 표의 모든 칸(처음 만든 순서)입니다.
    // 화면 표시와 진단이 표를 그대로 읽게 한다.
    const std::vector<std::pair<ProfileKey, CameraProfile>>& entries() const { return entries_; }

private:
    // slot 은 한 칸을 찾고 없으면 빈 칸을 만들어 돌려줍니다.
    // 학습·직접 저장이 '있으면 고치고 없으면 만든다' 를 한 곳에서 하게 한다.
    CameraProfile& slot(const ProfileKey& key);
    std::vector<std::pair<ProfileKey, CameraProfile>> entries_;
};

}  // namespace pi::decide
