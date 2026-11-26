#!/usr/bin/env python3
"""Raspberry Pi OS Desktop 에서 시스템 Python 3 로 통합 앱을 띄우는 실행 진입점입니다.

계층: UI(진입점). start_pi.sh 가 /usr/bin/python3 로 이 파일을 실행한다(시스템 OpenCV·Tk 를 쓰기 위해).
순서: native_hid.reserve_input_cpu() 로 HID 전용 CPU 를 앱 CPU 목록에서 먼저 빼고, 그 뒤 Tk 루트와
pi_app.ui.Application 을 만들어 Tk 메인 루프를 돈다. CPU 를 먼저 빼야 이후 만들어지는 앱 스레드가
affinity 를 물려받아 HID 코어(PI_HID_CPU, 기본 가장 큰 번호)를 쓰지 않는다.
"""
import tkinter as tk
from pi_app.ui import Application
from pi_app.native_hid import reserve_input_cpu

if __name__ == '__main__':
    # 스레드를 하나라도 만들기 전에 불러야 한다(affinity 는 새 스레드에 상속된다).
    reserve_input_cpu()
    root=tk.Tk()
    Application(root)
    root.mainloop()
