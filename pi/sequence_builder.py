#!/usr/bin/env python3
"""Standalone sequence authoring app; run sequences in the integrated app."""
import tkinter as tk
from pi_app.sequence_editor import SequenceEditor

if __name__ == '__main__':
    root=tk.Tk(); root.title('HID 시퀀스 만들기'); root.geometry('860x520')
    SequenceEditor(root).pack(fill='both',expand=True)
    root.mainloop()
