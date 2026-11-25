"""Runtime controls for battle positioning and editable HID sequences."""
from copy import deepcopy
import tkinter as tk
from tkinter import messagebox, ttk

from .sequence_editor import SequenceEditor


class BattleInputEditor(ttk.LabelFrame):
    def __init__(self, parent, settings, log):
        super().__init__(parent, text='전투 입력 설정', padding=8)
        self.settings = settings
        self.log = log
        ttk.Button(self, text='전투 시작 시퀀스', command=lambda: self.edit('시작', 'start')).grid(
            row=0, column=0, columnspan=2, sticky='w', pady=(0, 6))
        ttk.Label(self, text='앞쪽 거리 (노트북 px)').grid(row=1, column=1, padx=6)
        ttk.Label(self, text='화살표 1회 (ms)').grid(row=1, column=2, padx=6)
        self.target_values = []
        for index, target in enumerate(settings.data['targets'][:2]):
            row = index + 2
            label = f'{index + 1}번째 대상'
            ttk.Label(self, text=label).grid(row=row, column=0, sticky='w')
            values = [tk.StringVar(self, value=str(target[key])) for key in ('lead_px', 'pan_ms')]
            self.target_values.append(values)
            for column, value in enumerate(values, 1):
                ttk.Entry(self, width=8, textvariable=value).grid(row=row, column=column, pady=3)
            for column, (button, key) in enumerate((('공격 시퀀스', 'attack'), ('시점 복귀', 'return')), 3):
                ttk.Button(self, text=button, command=lambda i=index, k=key, b=button: self.edit(
                    f'{i + 1}번째 대상 · {b}', 'targets', i, k)).grid(row=row, column=column, padx=3)
        ttk.Label(self, text='퇴각 단계 간격 (ms)').grid(row=4, column=0, sticky='w', pady=4)
        self.retreat_gap = tk.StringVar(self, value=str(settings.data['retreat_gap_ms']))
        ttk.Entry(self, textvariable=self.retreat_gap, width=8).grid(row=4, column=1)
        for column, (button, stage) in enumerate((('메뉴 열기', 'open'), ('메뉴 선택', 'click'),
                                                  ('퇴각 확인', 'confirm')), 2):
            ttk.Button(self, text=button, command=lambda b=button, s=stage: self.edit(
                f'퇴각 · {b}', 'retreat', s)).grid(row=4, column=column, padx=3, pady=4)
        ttk.Button(self, text='거리·시간 저장', command=self.save_numbers).grid(row=5, column=0, sticky='w', pady=4)
        ttk.Label(self, text='다음 입력부터 적용 · 시점 복귀는 다음 대상이 있을 때 실행').grid(
            row=5, column=1, columnspan=4, sticky='w')

    def save_numbers(self):
        try:
            data = deepcopy(self.settings.data)
            for target, (lead, hold) in zip(data['targets'], self.target_values):
                target.update(lead_px=int(lead.get()), pan_ms=int(hold.get()))
            data['retreat_gap_ms'] = int(self.retreat_gap.get())
            self.settings.save(data)
            self.log('전투 거리·시간 저장')
        except (OSError, ValueError) as error:
            messagebox.showerror('전투 설정 저장', str(error), parent=self)

    def edit(self, title, *path):
        def node(data):
            for key in path[:-1]:
                data = data[key]
            return data

        key = path[-1]

        def updated(steps):
            data = deepcopy(self.settings.data)
            node(data)[key] = steps
            return data

        window = tk.Toplevel(self)
        window.title(title)
        window.transient(self.winfo_toplevel())
        window.grab_set()
        if key == 'attack':
            ttk.Label(window, text='설정한 거리만큼 적 앞에 마우스를 옮긴 후 이 시퀀스를 실행합니다.').pack(
                anchor='w', padx=8, pady=(8, 0))
        editor = SequenceEditor(window, check=lambda steps: self.settings.validate(updated(steps)),
                                named_points=('inward',) if key == 'start' else ())
        editor.steps = deepcopy(node(self.settings.data)[key])
        editor.refresh()
        editor.pack(fill='both', expand=True)

        def save():
            try:
                self.settings.save(updated(editor.steps))
                self.log(f'전투 시퀀스 저장 · {title}')
                window.destroy()
            except (OSError, ValueError) as error:
                messagebox.showerror('전투 시퀀스 저장', str(error), parent=window)

        ttk.Button(window, text='시퀀스 적용 및 저장', command=save).pack(pady=6)
