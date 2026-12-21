// 패턴별 카메라 이동 시간 표 구현입니다(camera_profile.hpp 설명 참고).
#include "decide/camera_profile.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace pi::decide {

namespace {

// apply_axis 는 축 하나의 부호 있는 시간을 화살표 이름·시간으로 나눠 저장합니다.
// 파일과 화면에는 사람이 읽기 쉬운 '화살표 + 시간' 으로 남기고, 계산은 부호 있는 값으로 하려고 둔다.
void apply_axis(long long signed_value, bool horizontal, std::string& arrow, long long& ms) {
    ms = std::llabs(signed_value);
    if (ms == 0) arrow.clear();
    else if (horizontal) arrow = signed_value > 0 ? "right" : "left";
    else arrow = signed_value > 0 ? "down" : "up";
}

// ewma 는 지수 가중 이동 평균 한 걸음입니다((1−α)·이전 + α·새 값, 정수 ms 로 반올림).
// 학습률 하나로 반응 속도와 안정성을 조절하게 한다(§7-2).
long long ewma(long long previous, long long measured, double alpha) {
    return std::llround((1 - alpha) * static_cast<double>(previous) + alpha * static_cast<double>(measured));
}

}  // namespace

long long CameraProfiles::signed_ms(const std::string& arrow, long long ms) {
    if (arrow == "left" || arrow == "up") return -ms;
    if (arrow == "right" || arrow == "down") return ms;
    return 0;
}

const CameraProfile* CameraProfiles::find(const ProfileKey& key) const {
    for (const auto& [entry_key, value] : entries_)
        if (entry_key == key) return &value;
    return nullptr;
}

CameraProfile& CameraProfiles::slot(const ProfileKey& key) {
    for (auto& [entry_key, value] : entries_)
        if (entry_key == key) return value;
    entries_.push_back({key, CameraProfile{}});
    return entries_.back().second;
}

void CameraProfiles::learn(const ProfileSample& sample, double alpha) {
    CameraProfile& entry = slot(sample.key);
    const bool first = entry.samples == 0;
    alpha = std::clamp(alpha, 0.0, 1.0);
    if (sample.h_signed_ms) {
        const long long previous = signed_ms(entry.h_arrow, entry.h_ms);
        apply_axis(first ? *sample.h_signed_ms : ewma(previous, *sample.h_signed_ms, alpha), true, entry.h_arrow, entry.h_ms);
    }
    if (sample.v_signed_ms) {
        const long long previous = signed_ms(entry.v_arrow, entry.v_ms);
        apply_axis(first ? *sample.v_signed_ms : ewma(previous, *sample.v_signed_ms, alpha), false, entry.v_arrow, entry.v_ms);
    }
    entry.samples += 1;
    if (sample.used_profile) {
        if (sample.extra_moves == 0) entry.success += 1;
        else entry.failure += 1;
        entry.extra_moves += sample.extra_moves;
    }
}

void CameraProfiles::put(const ProfileKey& key, const CameraProfile& value) {
    CameraProfile& entry = slot(key);
    entry.h_arrow = value.h_ms > 0 ? value.h_arrow : "";
    entry.h_ms = value.h_ms;
    entry.v_arrow = value.v_ms > 0 ? value.v_arrow : "";
    entry.v_ms = value.v_ms;
    if (entry.samples == 0) entry.samples = 1;
}

void CameraProfiles::erase(const ProfileKey& key) {
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [&](const auto& entry) { return entry.first == key; }),
                   entries_.end());
}

nlohmann::json CameraProfiles::to_json() const {
    nlohmann::json profiles = nlohmann::json::array();
    for (const auto& [key, value] : entries_)
        profiles.push_back({{"me", key.me},
                            {"target", key.target},
                            {"order", key.order},
                            {"h_arrow", value.h_arrow},
                            {"h_ms", value.h_ms},
                            {"v_arrow", value.v_arrow},
                            {"v_ms", value.v_ms},
                            {"samples", value.samples},
                            {"success", value.success},
                            {"failure", value.failure},
                            {"extra_moves", value.extra_moves}});
    return {{"profiles", profiles}};
}

CameraProfiles CameraProfiles::from_json(const nlohmann::json& data) {
    CameraProfiles out;
    if (!data.is_object() || !data.contains("profiles") || !data.at("profiles").is_array()) return out;
    for (const auto& item : data.at("profiles")) {
        try {
            const ProfileKey key{item.at("me").get<int>(), item.at("target").get<int>(), item.at("order").get<int>()};
            CameraProfile value;
            value.h_arrow = item.value("h_arrow", std::string());
            value.h_ms = std::max(0LL, item.value("h_ms", 0LL));
            value.v_arrow = item.value("v_arrow", std::string());
            value.v_ms = std::max(0LL, item.value("v_ms", 0LL));
            value.samples = item.value("samples", 0);
            value.success = item.value("success", 0);
            value.failure = item.value("failure", 0);
            value.extra_moves = item.value("extra_moves", 0);
            // 축과 맞지 않는 화살표는 버린다(가로 칸에 'up' 같은 값).
            if (value.h_arrow != "left" && value.h_arrow != "right") value.h_arrow.clear(), value.h_ms = 0;
            if (value.v_arrow != "up" && value.v_arrow != "down") value.v_arrow.clear(), value.v_ms = 0;
            out.slot(key) = value;
        } catch (const nlohmann::json::exception&) {
            // 형식이 틀린 칸 하나 때문에 표 전체를 버리지 않는다.
        }
    }
    return out;
}

}  // namespace pi::decide
