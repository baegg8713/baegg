"""Raspberry Pi 실시간 패킷 / BLE 자동 입력 앱 패키지입니다.

노트북 게임(거상)의 TCP 패킷(tshark)과 화면 JPEG 를 받아 해석·판단하고, Pi 를 BLE HID 로 노트북에 붙여 입력을 보낸다.
계층별 모듈: 외부 수신(services·screen), 해석·판단(packet_input·frame_input·decision·state·world·hunting·battle_camera),
순수 계산(algorithms·frame_analysis·battle_vision), HID(native_hid), UI(ui·battle_input_editor·sequence_editor).
진입점은 상위 디렉터리의 run_pi_app.py 다.
"""
# 패키지 버전 문자열입니다.
# ui.py 가 창 제목과 시작 로그에 찍어, 실제 Pi 에서 어느 판이 돌고 있는지 로그만 보고 구분하게 합니다.
__version__ = '0.4.0'
