// 색상 식별 모드의 몬스터 부대 검출입니다(new_battel_logic.md §3~§5).
// 단색 스킨 몬스터는 HP바 없이 색만으로 찾을 수 있고, 겹친 몬스터를 하나씩 나누지 않아도 부대의 밀집 위치만 알면 조준할 수 있다.
// 처리: HSV 마스크 → Opening·Closing → 연결 성분(작은 영역 제거) → 외접 사각형 간격으로 Union-Find 묶기 → 묶음마다 밀도 중심.
// 좌표는 모두 1280×720 frame px 이고, 전투 화면 영역(playfield) 안만 본다.
#pragma once

#include <opencv2/core.hpp>

#include "messages/frame.hpp"

namespace pi::interpret::vision {

// color_mask 는 playfield 영역의 색 마스크(잡음 제거 뒤, 255=색 픽셀)를 만듭니다.
// 검출과 진단(마스크 이미지)이 같은 마스크를 쓰게 하려고 따로 둔다. 결과 크기는 playfield 크기(960×610)다.
cv::Mat color_mask(const cv::Mat& frame, const msg::ColorDetectParams& params);

// observe_color_scene 은 1280×720 BGR 프레임에서 설정 색의 영역을 부대 단위로 묶어 돌려줍니다.
// 중앙 결과 배너가 덮였으면 조작할 수 없는 화면이라 묶음 없이 center_overlay=true 를 돌려준다.
// 각 묶음의 center 는 밀도 반경 창(정사각 (2r+1)²)의 색 픽셀 합이 가장 큰 위치 주변 픽셀의 무게중심이다.
//   외곽에 떨어진 몬스터 한 마리에 중심이 끌려가지 않게, 전체 무게중심 대신 가장 밀집한 곳을 쓴다(§3-2 방법 D).
msg::ColorScene observe_color_scene(const cv::Mat& frame, const msg::ColorDetectParams& params);

}  // namespace pi::interpret::vision
