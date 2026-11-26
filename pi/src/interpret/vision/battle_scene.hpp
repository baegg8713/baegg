// 전투 화면(1280×720)에서 체력바를 찾아 BattleScene 으로 돌려주는 판독입니다.
// 몬스터 스프라이트는 모양이 제각각이라 직접 찾기 어렵고, 체력바(붉은 채움 + 아래 파란 띠)는 모양이 일정해 조준 위치 단서로 쓴다.
// 원본: legacy/pi_app/battle_vision.py 의 observe_battle_scene. 미니맵↔화면 좌표 변환(project_target 등)은 판단 계층이 맡는다.
#pragma once

#include <opencv2/core.hpp>

#include "messages/frame.hpp"

namespace pi::interpret::vision {

// observe_battle_scene 은 1280×720 BGR 프레임에서 체력바를 찾습니다.
// 중앙에 밝은 결과 배너가 덮이면 조작할 수 없는 화면이라 체력바 없이 center_overlay=true 를 돌려준다.
// 색 범위·크기·발밑 비율은 실제 캡처에서 맞춘 값이다(OpenCV HSV: H 0~179). 좌표는 frame 픽셀.
msg::BattleScene observe_battle_scene(const cv::Mat& frame);

}  // namespace pi::interpret::vision
