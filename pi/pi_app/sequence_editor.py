"""Simple ordered sequence composer, reusable inside or outside the main UI."""
import json
import os
from copy import deepcopy
import tkinter as tk
from tkinter import ttk, filedialog, messagebox
from hid_sequence import validate_sequence


class SequenceButtons(ttk.Frame):
    def __init__(self, parent, path, run, cancel, guarded):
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
        for child in self.buttons.winfo_children():
            child.destroy()
        for index, item in enumerate(self.items):
            cell = ttk.Frame(self.buttons, padding=4)
            cell.grid(row=index // 4, column=index % 4, sticky='ew')
            ttk.Button(cell, text=item['name'],
                       command=lambda i=index: self.guarded(lambda: self.run(self.items[i]['steps']))).pack(fill='x')
            ttk.Button(cell, text='편집', command=lambda i=index: self.edit(i)).pack(fill='x')

    def add_button(self):
        if self.load_error:
            messagebox.showerror('버튼 추가', '저장된 버튼 JSON을 확인한 뒤 앱을 다시 열어 주세요.', parent=self)
            return
        self.edit(len(self.items))

    def edit(self, index):
        window = tk.Toplevel(self)
        window.title('시퀀스 버튼 편집')
        window.transient(self.winfo_toplevel())
        window.grab_set()
        item = self.items[index] if index < len(self.items) else {'name': f'시퀀스 {index + 1}', 'steps': []}
        name = tk.StringVar(master=window, value=item['name'])
        ttk.Entry(window, textvariable=name).pack(fill='x', padx=8, pady=4)
        editor = SequenceEditor(window)
        editor.steps = deepcopy(item['steps'])
        editor.refresh()
        editor.pack(fill='both', expand=True)

        def save_button():
            try:
                label = name.get().strip()
                if not label:
                    raise ValueError('버튼 이름을 입력하세요.')
                steps = editor.checked()
                items = self.items.copy()
                items[index:index + 1] = [{'name': label, 'steps': steps}]
                temporary = self.path.with_suffix('.tmp')
                temporary.write_text(json.dumps(items, ensure_ascii=False, indent=2), encoding='utf-8')
                os.replace(temporary, self.path)
                self.items = items
                self.refresh()
                window.destroy()
            except (OSError, ValueError) as error:
                messagebox.showerror('버튼 저장 오류', str(error), parent=window)

        ttk.Button(window, text='버튼 변경사항 저장', command=save_button).pack(pady=6)


class SequenceEditor(ttk.Frame):
    def __init__(self, parent, run=None, cancel=None, *, check=None, named_points=()):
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
        self.argument = tk.StringVar(value='960,540')
        ttk.Entry(bar,textvariable=self.argument,width=35).pack(side='left',padx=4)
        ttk.Button(bar,text='추가',command=self.add).pack(side='left')
        ttk.Button(bar,text='선택 수정',command=lambda: self.add(replace=True)).pack(side='left',padx=4)
        goto_help = 'x,y' + (' 또는 ' + ', '.join(named_points) if named_points else '')
        ttk.Label(self,text=f'goto: {goto_help} | wait: ms | click: 1 우 / 2 좌 | keyboard: 키 이름\n동작 사이 wait를 넣으세요. 유지 시간은 keydown → wait → keyup으로 지정합니다.').pack(anchor='w',pady=5)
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
        self.listbox.delete(0,'end')
        for index,step in enumerate(self.steps):
            self.listbox.insert('end',f'{index+1}. {json.dumps(step,ensure_ascii=False)}')

    def select(self, _event):
        if not self.listbox.curselection():
            return
        command, value = next(iter(self.steps[self.listbox.curselection()[0]].items()))
        if command == 'goto' and isinstance(value, dict):
            value = f'{value["x"]},{value["y"]}'
        elif command == 'keyboard_string':
            self.layout.set(value.get('layout', 'us'))
            value = value['text']
        self.command.set(command)
        self.argument.set('' if value is None else value)

    def add(self, replace=False):
        try:
            selected = self.listbox.curselection()
            if replace and not selected:
                return
            cmd,arg = self.command.get(),self.argument.get()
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
        if self.listbox.curselection():
            self.steps.pop(self.listbox.curselection()[0]); self.refresh()

    def move(self,delta):
        if self.listbox.curselection():
            i=self.listbox.curselection()[0]; j=i+delta
            if 0 <= j < len(self.steps):
                self.steps[i],self.steps[j]=self.steps[j],self.steps[i]
                self.refresh(); self.listbox.selection_set(j)

    def checked(self):
        self.check(self.steps)
        return self.steps

    def validate(self):
        try:
            self.checked(); messagebox.showinfo('검사','시퀀스 형식이 올바릅니다.')
        except Exception as error:
            messagebox.showerror('시퀀스 오류',str(error))

    def execute(self):
        try:
            self.run(self.checked())
        except Exception as error:
            messagebox.showerror('실행 오류',str(error))

    def save(self):
        try:
            self.checked()
            path=filedialog.asksaveasfilename(defaultextension='.json',filetypes=[('HID sequence','*.json')])
            if path:
                with open(path,'w',encoding='utf-8') as f: json.dump(self.steps,f,ensure_ascii=False,indent=2)
        except Exception as error:
            messagebox.showerror('저장 오류',str(error))

    def load(self):
        path=filedialog.askopenfilename(filetypes=[('HID sequence','*.json')])
        if path:
            try:
                with open(path,encoding='utf-8') as f: steps=json.load(f)
                self.check(steps)
                self.steps=steps; self.refresh()
            except Exception as error:
                messagebox.showerror('읽기 오류',str(error))
