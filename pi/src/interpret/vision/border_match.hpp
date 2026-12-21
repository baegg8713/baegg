// 미니맵 흰 시야 사각형의 고정 크기 테두리 매칭입니다(new_battel_logic.md §9).
// 부대 점이 테두리를 덮거나 JPEG 로 선이 끊기면 연결 성분 방식(find_white_boxes)은 사각형을 하나로 잇지 못한다.
// 사각형 크기(64×45)를 이미 알므로, 가능한 모든 위치에서 네 변의 흰 픽셀 일치율을 매겨 남은 테두리로 위치를 복원한다.
#pragma once

#include <optional>

#include <opencv2/core.hpp>

#include "messages/common.hpp"

namespace pi::interpret::vision {

// BorderMatch 는 테두리 매칭 결과입니다(미니맵 ROI px).
// center 는 find_white_boxes 와 같은 식(x+(w−1)/2, y+(h−1)/2)이라 두 방식의 중심을 섞어 써도 어긋나지 않는다.
struct BorderMatch {
    msg::PointF center;
    double score = 0;        // 보이는 변들의 평균 일치율(0~1)
    double runner_up = 0;    // 4px 넘게 떨어진 위치 중 두 번째로 높은 점수
};

// match_box_border 는 미니맵 ROI(BGR)에서 테두리 점수가 가장 높은 시야 사각형 위치를 찾습니다(min_score 미만이거나 애매하면 비어 있음).
// 크기는 64×45 에서 가로·세로 ±1px 까지, 아래 변은 ROI 밖으로 10px 까지 잘린 위치도 본다(잘린 변은 평균에서 뺀다).
// 1·2위 점수 차가 0.05 미만이거나 사각형 안쪽이 30% 넘게 흰색이면(흰 글자·이펙트) 믿지 않는다.
std::optional<BorderMatch> match_box_border(const cv::Mat& roi, double min_score);

}  // namespace pi::interpret::vision
