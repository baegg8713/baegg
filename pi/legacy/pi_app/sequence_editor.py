"""HID 시퀀스를 순서대로 만드는 단순 편집기로, 통합 앱 안팎에서 다시 씁니다.

계층: UI(Tk). 시퀀스는 hid_sequence 형식([{명령: 인자}, ...])의 리스트이고, 검사는 hid_sequence.validate_sequence
(또는 호출자가 넘긴 check)로 한다. 실행은 직접 하지 않고 호출자가 준 run 콜백에 맡긴다.
- SequenceEditor: 단계 추가·수정·삭제·이동, JSON 열기·저장·검사·실행. sequence_builder.py(독립 앱),
  pi_app/battle_input_editor.py(전투 입력 편집), SequenceButtons 의 편집 창이 쓴다.
- SequenceButtons: 통합 앱 시퀀스 탭(pi_app/ui.py). 이름 붙은 시퀀스 버튼 목록을 JSON 파일에 저장하고 누르면 실행한다.
모든 메서드는 Tk 메인 스레드에서 불린다. 화면 크기는 HID 계약의 1920×1080 으로 고정해 검사한다.
"""
import json
import os
from copy import deepcopy
import tkinter as tk
from tkinter import ttk, filedialog, messagebox
from hid_sequence import validate_sequence


class SequenceButtons(ttk.Frame):
    """SequenceButtons 는 저장된 시퀀스마다 실행 버튼과 편집 버튼을 보여 주는 프레임입니다.

    자주 쓰는 입력(예: 거상 실행·캐릭터 선택)을 파일을 열지 않고 한 번에 실행하려고 존재한다.
    목록은 path(JSON: [{"name": str, "steps": [...]}, ...])에 저장하고, 한 줄에 4개씩 격자로 놓는다.
    """
    def __init__(self, parent, path, run, cancel, guarded):
        """__init__ 은 버튼 목록 JSON 을 읽어 검증하고 버튼을 그립니다.

        읽기·검증이 실패하면 오류 문구만 보이고 load_error 를 켜, 깨진 파일을 새 목록으로 덮어써
        기존 버튼을 잃지 않게 추가를 막는다.
        run(steps) 은 실행 콜백, cancel 은 '실행 중단' 버튼 동작, guarded(action) 은 예외를 대화상자로 보여 주는 래퍼다.
        """
        super().__init__(parent, padding=8)
        self.path, self.run, self.guarded = path, run, guarded
        self.items = []
        ttk.Button(self, text='버튼 추가', command=self.add_button).pack(side='left', anchor='n')
        ttk.Button(self, text='실행 중단', command=cancel).pack(side='left', anchor='n', padx=6)
        self.buttons = ttk.Frame(self)
        self.buttons.pack(side='top', fill='both', expand=True)
        try:
            if path.exists():
                items = json.loads(path.read_text(encoding='utf-8'))
                if not isinstance(items, list):
                    raise ValueError('시퀀스 버튼 목록 형식 오류')
                # 하나라도 틀리면 전체를 거절한다(일부만 보이면 저장 때 나머지가 사라진다).
                for item in items:
                    if not isinstance(item['name'], str) or not item['name'].strip():
                        raise ValueError('버튼 이름이 비어 있습니다.')
                    validate_sequence(item['steps'], 1920, 1080)
                self.items = items
        except (OSError, ValueError, TypeError, KeyError) as error:
            ttk.Label(self.buttons, text=f'버튼 JSON 읽기 실패 · {error}').pack()
            self.load_error = True
            return
        self.load_error = False
        self.refresh()

    def refresh(self):
        """refresh 는 버튼 격자를 지우고 items 로 다시 그립니다.

        저장 뒤 목록이 바뀌면 이름·순서를 화면에 반영하려고 전체를 다시 만든다.
        """
        for child in self.buttons.winfo_children():
            child.destroy()
        for index, item in enumerate(self.items):
            cell = ttk.Frame(self.buttons, padding=4)
            cell.grid(row=index // 4, column=index % 4, sticky='ew')
            # i=index 기본 인자로 반복 변수의 현재 값을 묶는다(늦은 바인딩 방지).
            # 누르는 시점의 self.items[i] 를 읽어, 편집 저장 뒤에도 최신 단계가 실행된다.
            ttk.Button(cell, text=item['name'],
                       command=lambda i=index: self.guarded(lambda: self.run(self.items[i]['steps']))).pack(fill='x')
            ttk.Button(cell, text='편집', command=lambda i=index: self.edit(i)).pack(fill='x')

    def add_button(self):
        """add_button 은 목록 끝에 새 버튼을 만드는 편집 창을 엽니다.

        파일 읽기에 실패한 상태에서 저장하면 깨진(그러나 고칠 수 있는) 파일을 덮어쓰게 되므로 막는다.
        """
        if self.load_error:
            messagebox.showerror('버튼 추가', '저장된 버튼 JSON을 확인한 뒤 앱을 다시 열어 주세요.', parent=self)
            return
        self.edit(len(self.items))

    def edit(self, index):
        """edit 는 index 번째 버튼(없으면 새 버튼)의 이름·단계를 모달 창에서 편집합니다.

        편집기에는 사본(deepcopy)을 넘겨, 저장하지 않고 닫으면 원래 목록이 바뀌지 않게 한다.
        index == len(items) 면 새 버튼을 끝에 덧붙인다.
        """
        window = tk.Toplevel(self)
        window.title('시퀀스 버튼 편집')
        window.transient(self.winfo_toplevel())
        # grab_set 으로 편집 중 본 창 조작(같은 버튼 재편집 등)을 막는다.
        window.grab_set()
        item = self.items[index] if index < len(self.items) else {'name': f'시퀀스 {index + 1}', 'steps': []}
        name = tk.StringVar(master=window, value=item['name'])
        ttk.Entry(window, textvariable=name).pack(fill='x', padx=8, pady=4)
        editor = SequenceEditor(window)
        editor.steps = deepcopy(item['steps'])
        editor.refresh()
        editor.pack(fill='both', expand=True)

        def save_button():
            """save_button 은 이름과 단계를 검사해 목록 파일에 저장하고 창을 닫습니다.

            임시 파일에 쓴 뒤 os.replace 로 바꿔, 쓰는 도중 꺼져도 기존 파일이 반쯤 쓰인 채 남지 않게 한다.
            검사·저장 오류는 대화상자로 알리고 창을 열어 둔다.
            """
            try:
                label = name.get().strip()
                if not label:
                    raise ValueError('버튼 이름을 입력하세요.')
                steps = editor.checked()
                items = self.items.copy()
                # 슬라이스 대입: index 가 끝이면 덧붙이고, 아니면 그 자리 하나를 바꾼다.
                items[index:index + 1] = [{'name': label, 'steps': steps}]
                temporary = self.path.with_suffix('.tmp')
                temporary.write_text(json.dumps(items, ensure_ascii=False, indent=2), encoding='utf-8')
                os.replace(temporary, self.path)
                # 파일 저장이 성공한 뒤에만 화면 목록을 바꾼다.
                self.items = items
                self.refresh()
                window.destroy()
            except (OSError, ValueError) as error:
                messagebox.showerror('버튼 저장 오류', str(error), parent=window)

        ttk.Button(window, text='버튼 변경사항 저장', command=save_button).pack(pady=6)


class SequenceEditor(ttk.Frame):
    """SequenceEditor 는 명령 선택 + 인자 입력으로 시퀀스 단계를 쌓는 편집 프레임입니다.

    JSON 을 손으로 쓰면 형식 오류가 잦아, 명령별 인자 문자열을 알맞은 JSON 값으로 바꿔 넣어 준다.
    steps 는 hid_sequence 형식의 리스트이고 외부에서 바로 바꾼 뒤 refresh 를 불러도 된다.
    run 이 있으면 '실행'·'실행 중단' 버튼을 보인다. check 를 주면 기본 검사(validate_sequence, 1920×1080) 대신 쓴다.
    named_points 는 goto 에 좌표 대신 쓸 수 있는 이름 목록이다(이 경우 기본 검사로는 통과하지 않으므로 check 를 함께 준다).
    """
    def __init__(self, parent, run=None, cancel=None, *, check=None, named_points=()):
        """__init__ 은 명령 선택·인자 입력 줄, 도움말, 배열 선택, 단계 목록, 조작 버튼을 만듭니다.

        전투 입력처럼 시퀀스가 더 큰 설정의 일부인 경우 check 로 결합 후 검증을 하게 하려고 검사 함수를 주입받는다.
        """
        super().__init__(parent,padding=8)
        self.steps = []
        self.run = run
        self.cancel = cancel
        self.check = check if check is not None else lambda steps: validate_sequence(steps, 1920, 1080)
        self.named_points = named_points
        bar = ttk.Frame(self); bar.pack(fill='x')
        self.command = tk.StringVar(value='goto')
        commands = ('goto', 'wait', 'click', 'keyboard', 'keydown', 'keyup', 'mousedown', 'mouseup',
                    'keyboard_string', 'release')
        ttk.Combobox(bar,textvariable=self.command,values=commands,width=18,state='readonly').pack(side='left')
        # 기본 인자 960,540 은 1920×1080 화면의 가운데다.
        self.argument = tk.StringVar(value='960,540')
        ttk.Entry(bar,textvariable=self.argument,width=35).pack(side='left',padx=4)
        ttk.Button(bar,text='추가',command=self.add).pack(side='left')
        ttk.Button(bar,text='선택 수정',command=lambda: self.add(replace=True)).pack(side='left',padx=4)
        goto_help = 'x,y' + (' 또는 ' + ', '.join(named_points) if named_points else '')
        ttk.Label(self,text=f'goto: {goto_help} | wait: ms | click: 1 우 / 2 좌 | keyboard: 키 이름\n동작 사이 wait를 넣으세요. 유지 시간은 keydown → wait → keyup으로 지정합니다.').pack(anchor='w',pady=5)
        # keyboard_string 의 배열(us 또는 두벌식 ko_2set). 추가할 때만 읽는다.
        self.layout = tk.StringVar(value='us')
        ttk.Combobox(self,textvariable=self.layout,values=('us','ko_2set'),state='readonly',width=12).pack(anchor='w')
        self.listbox = tk.Listbox(self,height=12); self.listbox.pack(fill='both',expand=True,pady=6)
        self.listbox.bind('<<ListboxSelect>>', self.select)
        controls = ttk.Frame(self); controls.pack(fill='x')
        for label,fn in [('삭제',self.delete),('위로',lambda:self.move(-1)),('아래로',lambda:self.move(1)),('열기',self.load),('저장',self.save),('검사',self.validate)]:
            ttk.Button(controls,text=label,command=fn).pack(side='left',padx=2)
        if run:
            ttk.Button(controls,text='실행',command=self.execute).pack(side='left')
            ttk.Button(controls,text='실행 중단',command=cancel).pack(side='left')

    def refresh(self):
        """refresh 는 목록 상자를 steps 로 다시 채웁니다.

        각 줄을 "번호. JSON" 으로 보여 저장될 형태를 그대로 확인하게 한다(한글은 이스케이프하지 않는다).
        선택 상태는 지워지므로 필요한 호출자가 다시 선택한다.
        """
        self.listbox.delete(0,'end')
        for index,step in enumerate(self.steps):
            self.listbox.insert('end',f'{index+1}. {json.dumps(step,ensure_ascii=False)}')

    def select(self, _event):
        """select 는 목록에서 고른 단계를 명령·인자 입력칸에 채웁니다.

        '선택 수정'이 고른 단계의 값을 고쳐 쓰는 방식이라, 현재 값을 입력 형식(goto 는 "x,y")으로 되돌려 보여 준다.
        keyboard_string 은 text 만 입력칸에, layout 은 배열 선택에 넣는다(interval_ms 는 보이지 않는다).
        """
        if not self.listbox.curselection():
            return
        command, value = next(iter(self.steps[self.listbox.curselection()[0]].items()))
        # goto 값이 사전이 아니면(이름 붙은 지점 문자열) 그대로 보인다.
        if command == 'goto' and isinstance(value, dict):
            value = f'{value["x"]},{value["y"]}'
        elif command == 'keyboard_string':
            self.layout.set(value.get('layout', 'us'))
            value = value['text']
        self.command.set(command)
        self.argument.set('' if value is None else value)

    def add(self, replace=False):
        """add 는 입력칸의 명령·인자를 단계로 바꿔 끝에 덧붙이거나(replace=False) 선택 단계를 바꿉니다.

        인자 문자열을 명령별 JSON 값으로 바꾸는 일만 하고, 전체 규칙(wait 사이 끼우기 등)은 검사·저장 때 본다.
        keyboard_string 의 글자 간격은 80ms 로 고정해 넣는다(화면에서 바꿀 수 없다).
        변환 오류는 '입력 오류' 대화상자로 알린다.
        """
        try:
            selected = self.listbox.curselection()
            if replace and not selected:
                return
            cmd,arg = self.command.get(),self.argument.get()
            # named_points 에 있는 이름은 좌표로 바꾸지 않고 문자열 그대로 둔다(호출자의 check 가 해석한다).
            if cmd == 'goto' and arg not in self.named_points:
                x,y = map(int,arg.split(',')); arg={'x':x,'y':y}
            elif cmd in ('wait','click','mousedown','mouseup'):
                arg=int(arg)
            elif cmd == 'keyboard_string':
                arg={'text':arg,'interval_ms':80,'layout':self.layout.get()}
            elif cmd == 'release':
                arg=None
            if replace:
                self.steps[selected[0]] = {cmd: arg}
                self.refresh()
                self.listbox.selection_set(selected[0])
            else:
                self.steps.append({cmd: arg})
                self.refresh()
        except Exception as error:
            messagebox.showerror('입력 오류',str(error))

    def delete(self):
        """delete 는 선택한 단계를 지웁니다.

        선택이 없으면 아무 일도 하지 않는다(실수로 마지막 단계를 지우지 않게).
        """
        if self.listbox.curselection():
            self.steps.pop(self.listbox.curselection()[0]); self.refresh()

    def move(self,delta):
        """move 는 선택한 단계를 delta(-1 위, +1 아래)만큼 옮기고 옮긴 자리를 다시 선택합니다.

        연달아 눌러 여러 칸 옮길 수 있게 선택을 따라 옮긴다. 범위 밖이면 무시한다.
        """
        if self.listbox.curselection():
            i=self.listbox.curselection()[0]; j=i+delta
            if 0 <= j < len(self.steps):
                self.steps[i],self.steps[j]=self.steps[j],self.steps[i]
                self.refresh(); self.listbox.selection_set(j)

    def checked(self):
        """checked 는 steps 를 검사하고 통과하면 그 리스트를 돌려줍니다.

        저장·실행 전에 같은 검사를 거치게 하려는 공용 진입점이다. 실패하면 check 의 예외(ValueError 등)가 그대로 나간다.
        사본이 아니라 steps 자체를 돌려준다.
        """
        self.check(self.steps)
        return self.steps

    def validate(self):
        """validate 는 '검사' 버튼으로, 검사 결과를 대화상자로 알립니다.

        실행·저장 없이 형식만 미리 확인하게 하려고 존재한다.
        """
        try:
            self.checked(); messagebox.showinfo('검사','시퀀스 형식이 올바릅니다.')
        except Exception as error:
            messagebox.showerror('시퀀스 오류',str(error))

    def execute(self):
        """execute 는 검사를 통과한 단계를 run 콜백으로 실행합니다.

        검사 실패나 실행 제출 오류를 '실행 오류' 대화상자로 보여 Tk 콜백 예외가 묻히지 않게 한다.
        run 의 반환값(Future 등)은 쓰지 않는다.
        """
        try:
            self.run(self.checked())
        except Exception as error:
            messagebox.showerror('실행 오류',str(error))

    def save(self):
        """save 는 검사를 통과한 단계를 사용자가 고른 JSON 파일에 저장합니다.

        잘못된 시퀀스가 파일로 남아 나중에 실행 시 실패하지 않도록 저장 전에 검사한다.
        대화상자에서 취소하면(빈 경로) 아무것도 쓰지 않는다.
        """
        try:
            self.checked()
            path=filedialog.asksaveasfilename(defaultextension='.json',filetypes=[('HID sequence','*.json')])
            if path:
                with open(path,'w',encoding='utf-8') as f: json.dump(self.steps,f,ensure_ascii=False,indent=2)
        except Exception as error:
            messagebox.showerror('저장 오류',str(error))

    def load(self):
        """load 는 JSON 파일을 열어 검사를 통과하면 편집 중인 단계를 바꿉니다.

        검사를 먼저 해, 잘못된 파일을 열어도 지금 편집 중인 단계가 사라지지 않게 한다.
        """
        path=filedialog.askopenfilename(filetypes=[('HID sequence','*.json')])
        if path:
            try:
                with open(path,encoding='utf-8') as f: steps=json.load(f)
                self.check(steps)
                self.steps=steps; self.refresh()
            except Exception as error:
                messagebox.showerror('읽기 오류',str(error))
