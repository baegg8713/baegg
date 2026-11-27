/*
 * [파일 개요: decide/random.hpp]
 * (앱으로서 설명) 판단 계층(decide)이 "무작위"가 필요한 두 곳 - 자동 우클릭 사이 간격(0.70~0.80초 균등 추첨)과
 *   포만감 회복 확률 추첨 - 에서 쓰는 난수 공급원입니다. Hunter 가 이 인터페이스로만 난수를 받습니다.
 * (개발지식을 위한 설명) "난수도 외부 의존성이다"라는 원칙입니다. 코드가 전역 난수 함수를 직접 부르면 테스트가
 *   결과를 예측할 수 없습니다. 그래서 인터페이스(Random)를 두고 운영에서는 MersenneRandom, 테스트에서는
 *   정해진 값을 돌려주는 가짜 구현을 생성자로 넣습니다(의존성 주입, Dependency Injection).
 *   tests/decide/engine_fixture.hpp 가 그 가짜 구현을 씁니다.
 * (언어/문법 설명) 헤더 전용(header-only) 파일입니다. .cpp 없이 클래스 정의와 인라인 멤버 함수가 모두 여기 있습니다.
 */
// 판단 계층이 쓰는 난수 원천입니다(클릭 간격 지터, 포만감 회복 추첨).
// Python random 모듈을 직접 부르던 것을 인터페이스로 바꿔, 테스트·재생(replay)이 뽑힌 값을 주입하게 합니다.
#pragma once  // (언어/문법 설명) #pragma once: 한 번역 단위에서 이 헤더가 여러 번 include 돼도 한 번만 읽게 하는 include guard.

#include <cstdint>  // (언어/문법 설명) std::uint64_t 같은 고정 폭 정수 타입을 쓰려고 include 한다.
#include <random>  // (언어/문법 설명) <random>: mt19937_64 엔진·분포(distribution)·random_device 가 들어 있는 표준 헤더.

namespace pi::decide {  // (언어/문법 설명) C++17 중첩 namespace 문법. namespace pi { namespace decide { ... } } 와 같다.

/*
 * (앱으로서 설명) 판단 계층 전체가 공유하는 난수 "형태"입니다. Hunter 는 이 타입의 참조만 들고 있어서
 *   진짜 난수인지 테스트용 고정값인지 모릅니다.
 * (개발지식을 위한 설명) 전략(Strategy) 패턴/포트(Port) 인터페이스입니다. 구현을 바꿔 끼우는 지점을 최소한의
 *   메서드 두 개로 좁혀, 가짜 구현을 만들기 쉽게 했습니다. Python random.uniform/random.random 과 의미를 맞춰
 *   Python 판으로 만든 골든 데이터와 같은 결과를 재현할 수 있습니다.
 * (언어/문법 설명) 순수 가상 함수(= 0)가 있는 클래스는 추상 클래스라 직접 객체를 만들 수 없고,
 *   상속받은 클래스가 모두 구현(override)해야 합니다.
 */
// Random 은 난수 원천 인터페이스입니다(Python random.uniform / random.random 과 같은 뜻).
// 판단 결과가 난수에 달린 곳을 테스트에서 고정하려고 형태만 둔다.
class Random {
public:
    virtual ~Random() = default;  // (언어/문법 설명) 가상 소멸자. 기반 클래스 포인터로 delete 할 때 파생 클래스 소멸자가 불리게 하려면 필수. = default 는 컴파일러 기본 구현 사용.
    // uniform 은 [a, b] 범위의 실수입니다(Python random.uniform).
    // 자동 우클릭 간격을 매번 다르게 하는 데 쓴다.
    virtual double uniform(double a, double b) = 0;  // (언어/문법 설명) virtual ... = 0: 순수 가상 함수. 구현이 없고 파생 클래스가 반드시 정의해야 한다.
    // random 은 [0, 1) 실수입니다(Python random.random).
    // 포만감 회복 확률 추첨에 쓴다.
    virtual double random() = 0;
};

/*
 * (앱으로서 설명) 실제 앱 실행(App 조립)에서 쓰는 기본 난수 구현입니다.
 * (개발지식을 위한 설명) 메르센 트위스터(mt19937_64)는 빠르고 주기가 매우 긴 의사난수 생성기(PRNG)입니다.
 *   암호용은 아니지만 클릭 간격을 흔드는 용도로는 충분합니다. seed 를 고정하면 같은 순서의 값이 나와 재현 가능합니다.
 * (언어/문법 설명) public 상속(: public Random)으로 Random 의 인터페이스를 그대로 공개하고 override 로 구현합니다.
 */
// MersenneRandom 은 mt19937_64 를 쓰는 기본 구현입니다.
// 앱 실행에는 예측할 수 없는 값이면 충분해서 표준 엔진을 그대로 쓴다.
class MersenneRandom : public Random {
public:
    // MersenneRandom 은 seed 로 엔진을 만듭니다(기본은 random_device).
    // 테스트가 seed 를 고정하면 같은 순서의 값을 얻는다.
    explicit MersenneRandom(std::uint64_t seed = std::random_device{}()) : engine_(seed) {}  // (언어/문법 설명) explicit: 정수→MersenneRandom 암시적 변환 금지. 기본 인자 std::random_device{}() 는 임시 객체를 만들고 즉시 () 로 호출해 seed 값을 얻는다. ": engine_(seed)" 는 멤버 초기화 리스트.
    double uniform(double a, double b) override { return a + (b - a) * random(); }  // (언어/문법 설명) override: 기반 클래스의 가상 함수를 재정의한다는 표시. 시그니처가 틀리면 컴파일 오류가 나서 실수를 막는다.
    double random() override { return std::uniform_real_distribution<double>(0.0, 1.0)(engine_); }  // (언어/문법 설명) 분포 객체를 임시로 만들고 바로 engine_ 을 넣어 호출한다. 분포는 [0,1) 범위의 균등 실수를 낸다.

private:
    std::mt19937_64 engine_;  // (언어/문법 설명) 멤버 변수 끝의 밑줄(engine_)은 지역 변수와 구별하려는 이 코드베이스의 명명 관례.
};

}  // namespace pi::decide
