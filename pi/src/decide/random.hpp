// 판단 계층이 쓰는 난수 원천입니다(클릭 간격 지터, 포만감 회복 추첨).
// Python random 모듈을 직접 부르던 것을 인터페이스로 바꿔, 테스트·재생(replay)이 뽑힌 값을 주입하게 합니다.
#pragma once

#include <cstdint>
#include <random>

namespace pi::decide {

// Random 은 난수 원천 인터페이스입니다(Python random.uniform / random.random 과 같은 뜻).
// 판단 결과가 난수에 달린 곳을 테스트에서 고정하려고 형태만 둔다.
class Random {
public:
    virtual ~Random() = default;
    // uniform 은 [a, b] 범위의 실수입니다(Python random.uniform).
    // 자동 우클릭 간격을 매번 다르게 하는 데 쓴다.
    virtual double uniform(double a, double b) = 0;
    // random 은 [0, 1) 실수입니다(Python random.random).
    // 포만감 회복 확률 추첨에 쓴다.
    virtual double random() = 0;
};

// MersenneRandom 은 mt19937_64 를 쓰는 기본 구현입니다.
// 앱 실행에는 예측할 수 없는 값이면 충분해서 표준 엔진을 그대로 쓴다.
class MersenneRandom : public Random {
public:
    // MersenneRandom 은 seed 로 엔진을 만듭니다(기본은 random_device).
    // 테스트가 seed 를 고정하면 같은 순서의 값을 얻는다.
    explicit MersenneRandom(std::uint64_t seed = std::random_device{}()) : engine_(seed) {}
    double uniform(double a, double b) override { return a + (b - a) * random(); }
    double random() override { return std::uniform_real_distribution<double>(0.0, 1.0)(engine_); }

private:
    std::mt19937_64 engine_;
};

}  // namespace pi::decide
