"""전투 조준 거리·화살표 시간과 편집 가능한 HID 시퀀스를 실행 중에 바꾸는 Tk 패널입니다.

계층: UI. ui.py 가 전투 탭에 `BattleInputEditor(battle, decision.battle_inputs, log)` 로 붙인다.
값을 고치면 battle_inputs.BattleInputs.save 로 검증·저장하고, BattleCamera 는 다음 입력부터
settings.data 를 다시 읽으므로 재시작 없이 적용된다. 시퀀스 편집은 sequence_editor.SequenceEditor 를 쓴다.
모든 메서드는 Tk 메인 스레드에서만 불린다.
"""
from copy import deepcopy
import tkinter as tk
from tkinter import messagebox, ttk

from .sequence_editor import SequenceEditor


class BattleInputEditor(ttk.LabelFrame):
    """BattleInputEditor 는 전투 시작·대상별 공격/복귀·퇴각 단계 입력을 편집하는 프레임입니다.

    설정 파일을 손으로 고치지 않고도 실전에서 거리·시간을 조정하려고 두었고,
    저장은 항상 BattleInputs.validate 를 통과한 사본으로만 해 잘못된 설정이 전투 중에 쓰이지 않게 합니다.
    """

    def __init__(self, parent, settings, log):
        """__init__ 은 버튼·입력칸을 grid 로 배치하고 현재 설정값으로 채웁니다.

        settings 는 BattleInputs, log 는 UI 로그 한 줄을 남기는 콜백입니다.
        대상 행은 settings.data['targets'] 3개 중 앞의 2개만 만든다(전투는 상대 두 부대만 진행하기 때문).
        """
        super().__init__(parent, text='전투 입력 설정', padding=8)
        self.settings = settings
        self.log = log
        ttk.Button(self, text='전투 시작 시퀀스', command=lambda: self.edit('시작', 'start')).grid(
            row=0, column=0, columnspan=2, sticky='w', pady=(0, 6))
        ttk.Label(self, text='앞쪽 거리 (노트북 px)').grid(row=1, column=1, padx=6)
        ttk.Label(self, text='화살표 1회 (ms)').grid(row=1, column=2, padx=6)
        self.target_values = []
        # 세 번째 대상 설정은 validate 가 요구해 저장돼 있지만, decision 이 상대 2부대 전투만 진행하므로 화면에 내놓지 않는다.
        for index, target in enumerate(settings.data['targets'][:2]):
            row = index + 2
            label = f'{index + 1}번째 대상'
            ttk.Label(self, text=label).grid(row=row, column=0, sticky='w')
            values = [tk.StringVar(self, value=str(target[key])) for key in ('lead_px', 'pan_ms')]
            self.target_values.append(values)
            for column, value in enumerate(values, 1):
                ttk.Entry(self, width=8, textvariable=value).grid(row=row, column=column, pady=3)
            # lambda 기본 인자로 루프 변수를 묶어야 버튼마다 자기 대상·키를 연다(늦은 바인딩 방지).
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
        """save_numbers 는 입력칸의 앞쪽 거리·화살표 시간·퇴각 간격을 정수로 읽어 저장합니다.

        사본(deepcopy)을 고친 뒤 save 에 넘겨, 검증에 실패해도 실행 중인 settings.data 는 그대로 남깁니다.
        정수 변환 실패·범위 오류(ValueError)와 파일 오류(OSError)는 오류 대화상자로만 알린다.
        """
        try:
            data = deepcopy(self.settings.data)
            # zip 이 짧은 쪽(화면에 있는 2개)에서 멈추므로 세 번째 대상 값은 기존 값이 유지된다.
            for target, (lead, hold) in zip(data['targets'], self.target_values):
                target.update(lead_px=int(lead.get()), pan_ms=int(hold.get()))
            data['retreat_gap_ms'] = int(self.retreat_gap.get())
            self.settings.save(data)
            self.log('전투 거리·시간 저장')
        except (OSError, ValueError) as error:
            messagebox.showerror('전투 설정 저장', str(error), parent=self)

    def edit(self, title, *path):
        """edit 는 settings.data 안 path 위치의 시퀀스를 모달 창의 SequenceEditor 로 엽니다.

        편집기 단계마다 전체 설정을 대신 바꿔 validate 해서, 시퀀스만 보면 맞아도 결합 후 틀리는 경우(공격+복귀)를 잡습니다.
        path 예: ('start',), ('targets', 0, 'attack'), ('retreat', 'open').
        """
        def node(data):
            """node 는 path 의 마지막 키 직전까지 따라 내려가 시퀀스를 담은 부모 컨테이너를 돌려줍니다.

            실행 중 설정과 사본 양쪽에 같은 경로를 적용해야 해서 함수로 묶었습니다.
            """
            for key in path[:-1]:
                data = data[key]
            return data

        key = path[-1]

        def updated(steps):
            """updated 는 현재 설정의 사본에 steps 를 끼운 전체 설정을 돌려줍니다.

            검증과 저장이 같은 결합 결과를 보게 하고, 원본 settings.data 를 건드리지 않기 위해서입니다.
            """
            data = deepcopy(self.settings.data)
            node(data)[key] = steps
            return data

        window = tk.Toplevel(self)
        window.title(title)
        window.transient(self.winfo_toplevel())
        # 편집 중 다른 버튼으로 두 번째 창을 열어 서로 덮어쓰지 않게 입력을 이 창에 묶는다.
        window.grab_set()
        if key == 'attack':
            ttk.Label(window, text='설정한 거리만큼 적 앞에 마우스를 옮긴 후 이 시퀀스를 실행합니다.').pack(
                anchor='w', padx=8, pady=(8, 0))
        # 'inward' 는 시작 시퀀스에서만 내 방향별 좌표로 바뀌는 이름 있는 지점이다(battle_inputs.resolve_start).
        editor = SequenceEditor(window, check=lambda steps: self.settings.validate(updated(steps)),
                                named_points=('inward',) if key == 'start' else ())
        editor.steps = deepcopy(node(self.settings.data)[key])
        editor.refresh()
        editor.pack(fill='both', expand=True)

        def save():
            """save 는 편집한 단계를 저장하고 창을 닫습니다.

            실패하면 창을 열어 둔 채 오류를 보여, 사용자가 편집 내용을 잃지 않고 고칠 수 있게 합니다.
            """
            try:
                self.settings.save(updated(editor.steps))
                self.log(f'전투 시퀀스 저장 · {title}')
                window.destroy()
            except (OSError, ValueError) as error:
                messagebox.showerror('전투 시퀀스 저장', str(error), parent=window)

        ttk.Button(window, text='시퀀스 적용 및 저장', command=save).pack(pady=6)
