// 색상 식별 모드의 조준 진단 이미지(aim_overlay.jpg) 그리기입니다(new_battel_logic.md §17-1).
// 조준이 틀렸을 때 몬스터 중심·아군 기준점·조준선 중 어디가 틀렸는지 한 장으로 가르려고, 공격 직전 화면에 계산 값을 그린다.
// 판단 계층은 영상 라이브러리를 모르므로 값(JSON)만 보내고, 그리기는 파일을 쓰는 저장 adapter 의 기록 스레드가 한다.
#pragma once

#include <nlohmann/json.hpp>

#include "messages/common.hpp"

namespace pi::adapters::storage_detail {

// draw_aim_overlay 는 JPEG 위에 overlay(판단 계층의 조준 진단: 노트북 px 좌표)를 그린 새 JPEG 를 돌려줍니다(디코드 실패면 원본).
// 표시: 색 묶음 사각형(초록, 대상은 굵게)·스킨 중심(흰 원)·보정 몬스터 기준점(빨강)·아군 기준점(파랑)·보정 아군(청록)·조준점(노랑)·조준선(청록)
//   과 오른쪽 위 수치 문구. 진단이 앱을 멈추면 안 되므로 그리기 실패는 원본을 그대로 저장한다.
msg::Bytes draw_aim_overlay(const msg::Bytes& jpeg, const nlohmann::ordered_json& overlay);

}  // namespace pi::adapters::storage_detail
