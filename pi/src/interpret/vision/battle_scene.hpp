/*
 * [파일 개요] src/interpret/vision/battle_scene.hpp
 * (앱으로서 설명) 전투 중 화면에서 "적 체력바" 를 찾아 조준 위치의 단서를 만드는 판독 함수의 선언입니다.
 *   흐름: 노트북 화면 JPEG → ScreenAdapter(FrameReceived) → FrameInterpreter 판독 스레드 → classify_battle_frame(Camera 모드)
 *   → observe_battle_scene → FrameReading.scene → 판단 계층 BattleCamera::visible_enemy_group 가 조준점을 정합니다.
 * (개발지식을 위한 설명) 판독은 "순수 함수" 입니다. 같은 이미지를 넣으면 항상 같은 결과가 나오고 버스·스레드·상태를 모르므로
 *   골든 이미지(tests/data/vision/frames.bin)로 단위 테스트하기 쉽습니다.
 * (언어/문법 설명) 헤더에는 선언만, 구현은 battle_scene.cpp 에 둡니다. cv::Mat 은 OpenCV 의 행렬(이미지) 타입입니다.
 */
// 전투 화면(1280×720)에서 체력바를 찾아 BattleScene 으로 돌려주는 판독입니다.
// 몬스터 스프라이트는 모양이 제각각이라 직접 찾기 어렵고, 체력바(붉은 채움 + 아래 파란 띠)는 모양이 일정해 조준 위치 단서로 쓴다.
// 원본: legacy/pi_app/battle_vision.py 의 observe_battle_scene. 미니맵↔화면 좌표 변환(project_target 등)은 판단 계층이 맡는다.
#pragma once

#include <opencv2/core.hpp>  // (언어/문법 설명) cv::Mat 등 OpenCV 핵심 타입. <> 는 시스템/외부 라이브러리 헤더 경로에서 찾는다

#include "messages/frame.hpp"  // (개발지식을 위한 설명) 결과 타입 msg::BattleScene 은 계층 사이 계약(messages)에 있다. 판독 계층은 messages 만 include 할 수 있다(check_layers)

namespace pi::interpret::vision {

/*
 * (앱으로서 설명) 1280×720 프레임 전체에서 붉은 체력바 + 아래 파란 띠 쌍을 찾고, 각 체력바의 "발밑점"(몬스터가 서 있는 위치 추정)을 돌려줍니다.
 *   화면 가운데에 전투 결과 배너가 덮여 있으면 그 아래를 믿을 수 없어 center_overlay=true 만 돌려줍니다(판단 계층은 이때 공격하지 않음).
 * (개발지식을 위한 설명) 색 기반 객체 검출의 전형: BGR→HSV 변환 → inRange 로 색 마스크 → 형태학(morphology) 열림/닫힘으로 잡음 정리
 *   → 연결 성분(connected components)으로 덩어리 찾기 → 크기·채움 비율로 걸러내기.
 * (언어/문법 설명) const cv::Mat& 는 큰 이미지를 복사하지 않고 읽기 전용 참조로 받는 관용 표현입니다.
 */
// observe_battle_scene 은 1280×720 BGR 프레임에서 체력바를 찾고 각 바의 몬스터 중심(anchor)을 정합니다.
// 중앙에 밝은 결과 배너가 덮이면 조작할 수 없는 화면이라 체력바 없이 center_overlay=true 를 돌려준다.
// anchor 는 x 가 HP바 가운데, y 가 HP바 아래 끝에서 center_offset(프레임 px, 앱 설정 hp_offset_px 를 바꾼 값) 아래다.
// 몬스터 키는 전투마다 달라 바 크기로 추정하지 않고 사용자가 맞춘 값을 쓴다. 색 범위·크기는 실제 캡처에서 맞춘 값이다(OpenCV HSV: H 0~179).
msg::BattleScene observe_battle_scene(const cv::Mat& frame, double center_offset);

// center_banner 는 1280×720 프레임 중앙에 밝은 결과 배너가 덮였는지 돌려줍니다.
// 체력바 판독과 색상 판독이 같은 기준으로 '조작할 수 없는 화면' 을 판단하게 하려고 공개한다.
bool center_banner(const cv::Mat& frame);

}  // namespace pi::interpret::vision
