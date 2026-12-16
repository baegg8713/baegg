/*
 * [파일 개요] src/common/screen_geometry.hpp — 화면 좌표계 상수
 *
 * (앱으로서 설명)
 *   노트북 화면은 1920×1080 이고(HID 마우스 좌표 기준), 노트북 송신기는 이를 1280×720 으로 줄여 JPEG 로 보낸다(판독 기준).
 *   전투 화면에서 체력바를 찾는 영역(playfield), 미니맵 1px 이 화면 몇 px 인지(viewport scale) 같은 값이 여기 있다.
 *   영상 판독(interpret/vision)과 판단(decide, 조준 계산)이 같이 쓴다.
 *
 * (개발지식을 위한 설명)
 *   "매직 넘버" 를 이름 있는 상수로 모아 두면 의미가 드러나고, 해상도가 바뀔 때 고칠 곳이 한 군데가 된다.
 *   좌표계가 여러 개인 시스템에서는 변환 기준을 한 파일에 모아 두는 것이 버그 예방에 중요하다.
 *
 * (언어/문법 설명) inline constexpr 변수: 헤더에 정의해도 링크 충돌이 없고 컴파일 시간 상수로 쓸 수 있다. k 접두어는 상수 이름 관례.
 */
// 화면 좌표계 상수입니다(수신 프레임·노트북 데스크톱·전투 영역·미니맵 시야 배율).
// 해석 계층(화면 판독)과 판단 계층(조준 계산)이 같은 값을 써야 하는데 서로 include 할 수 없으므로 common 에 한 벌만 둡니다.
// 원본: legacy/pi_app/battle_vision.py 상단 상수.
#pragma once

namespace pi::common {

// kFrameWidth·kFrameHeight 는 노트북 송신기가 보내는 프레임 크기(픽셀)입니다.
// 1920×1080 데스크톱을 1280×720 으로 줄여 보내는 것이 판독 기준이라, 다른 크기 프레임은 판독하지 않는다.
inline constexpr int kFrameWidth = 1280;
inline constexpr int kFrameHeight = 720;

// kFrameCenterX·Y 는 프레임 중앙입니다. 미니맵 시야 중심이 화면 중앙에 대응한다는 가정의 기준점이다.
inline constexpr double kFrameCenterX = 640;
inline constexpr double kFrameCenterY = 360;

// kDesktopFrameWidth·Height 는 노트북 데스크톱 크기입니다(HID 좌표 기준, common/sequence.hpp 의 kDesktopWidth 와 같다).
inline constexpr int kDesktopFrameWidth = 1920;
inline constexpr int kDesktopFrameHeight = 1080;

// kPlayfield* 는 프레임 안의 전투 화면 영역(left, top, right, bottom; 오른쪽·아래 제외)입니다.
// 좌우 레터박스와 하단 미니맵·UI 를 빼서, 체력바 판독과 조준점이 그 밖으로 나가지 않게 한다.
inline constexpr int kPlayfieldLeft = 160;
inline constexpr int kPlayfieldTop = 0;
inline constexpr int kPlayfieldRight = 1120;
inline constexpr int kPlayfieldBottom = 610;

// kDefaultViewportScaleX·Y 는 미니맵 1픽셀이 프레임에서 몇 픽셀인지의 기본값입니다(흰 시야 사각형 기준 실측값).
// 전투마다 비율이 달라 실제 값은 전투 입력 설정(viewport_scale_x·y)이 정하고, 설정 파일에 값이 없을 때만 이 값을 채운다.
inline constexpr double kDefaultViewportScaleX = 15.5;
inline constexpr double kDefaultViewportScaleY = 16.0;

// kViewportBoxWidth·Height 는 미니맵 흰 시야 사각형의 크기(미니맵 ROI px)입니다.
// 판독(흰 사각형 찾기)과 판단(대상 점이 사각형 안에 들어왔는지)이 같은 크기를 써야 해서 한 곳에 둔다.
inline constexpr int kViewportBoxWidth = 64;
inline constexpr int kViewportBoxHeight = 45;

// kMinimapCenterX·Y 는 미니맵 마름모(= 전투 맵)의 정중앙(미니맵 ROI px)입니다.
// 방향 판정과 아군 위치의 맵 중앙 보정이 같은 중심을 쓰게 한다.
inline constexpr double kMinimapCenterX = 117;
inline constexpr double kMinimapCenterY = 61;

// kDefaultHpCenterOffsetPx 는 HP바 아래 끝에서 몬스터 중심까지 거리의 기본값(데스크톱 px)입니다.
// 몬스터마다 키가 달라 실제 값은 전투 입력 설정(hp_offset_px)이 정하고, 설정 파일에 값이 없을 때만 이 값을 채운다.
inline constexpr int kDefaultHpCenterOffsetPx = 100;

// desktop_to_frame_y 는 데스크톱 세로 px 를 프레임 세로 px 로 바꿉니다.
// 사용자는 노트북(데스크톱) px 로 설정하고 판독은 1280×720 프레임에서 하므로 단위를 한 곳에서 맞춘다.
constexpr double desktop_to_frame_y(double desktop_px) {
    return desktop_px * kFrameHeight / kDesktopFrameHeight;
}

// kAssociationRadius 는 체력바를 미니맵 부대 점에 대응시킬 때 허용하는 거리(미니맵 픽셀)입니다.
// 이보다 멀면 다른 부대의 바로 보고 조준에 쓰지 않는다.
inline constexpr double kAssociationRadius = 8.0;

}  // namespace pi::common
