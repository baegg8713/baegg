#!/usr/bin/env python3
"""HID 시퀀스를 작성만 하는 독립 실행 앱입니다. 실행은 통합 앱에서 합니다.

계층: UI(도구). `python3 sequence_builder.py` 로 Tk 창 하나에 pi_app.sequence_editor.SequenceEditor 만 띄운다.
run 을 넘기지 않으므로 '실행' 버튼이 없고, BLE·패킷 캡처 없이 Pi 가 아닌 곳에서도 시퀀스 JSON 을 만들 수 있다.
저장한 JSON 은 통합 앱 시퀀스 탭에서 열어 실행한다(PI_APP_README.md).
"""
import tkinter as tk
from pi_app.sequence_editor import SequenceEditor

if __name__ == '__main__':
    # 창 크기 860x520 은 편집 목록 12줄과 버튼 줄이 한 화면에 들어가는 크기로 보인다.
    root=tk.Tk(); root.title('HID 시퀀스 만들기'); root.geometry('860x520')
    SequenceEditor(root).pack(fill='both',expand=True)
    root.mainloop()
