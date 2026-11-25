#!/usr/bin/env python3
"""Launch on Raspberry Pi OS Desktop with system Python 3."""
import tkinter as tk
from pi_app.ui import Application
from pi_app.native_hid import reserve_input_cpu

if __name__ == '__main__':
    reserve_input_cpu()
    root=tk.Tk()
    Application(root)
    root.mainloop()
