"""PicoPod Tool: install the firmware on a Raspberry Pi Pico 2 W and read the diagnostic log.

Small window (tkinter) around the official picotool. Expected next to this program (release zip):
  picotool(.exe), PicoPod.uf2, PicoPod-log.uf2
The Pico must be in BOOTSEL mode: hold the BOOTSEL button while plugging it in.

Run from source: python tools/picopod_tool.py [--dir <folder with picotool and UF2 files>]
"""
import os
import queue
import shutil
import subprocess
import sys
import threading
import time
from datetime import datetime
from pathlib import Path

import tkinter as tk
from tkinter import filedialog, messagebox, scrolledtext

import plog

LOG_START, LOG_END = 0x10200000, 0x103F0000      # firmware/src/common/flash_layout.h
FW_FILES = {"normal": "PicoPod.uf2", "log": "PicoPod-log.uf2"}
POLL_MS = 2000
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)   # no console window per picotool call (Windows)


def base_dir(argv) -> Path:
    """Folder with picotool and the UF2 files: --dir, else next to the executable/script."""
    if "--dir" in argv:
        return Path(argv[argv.index("--dir") + 1])
    if getattr(sys, "frozen", False):
        exe = Path(sys.executable).resolve()
        # macOS app bundle: PicoPodTool.app/Contents/MacOS/PicoPodTool -> folder containing the .app
        if exe.parent.name == "MacOS" and exe.parent.parent.name == "Contents":
            return exe.parents[3]
        return exe.parent
    return Path(__file__).resolve().parent


def find_picotool(folder: Path) -> str:
    for name in ("picotool.exe", "picotool"):
        p = folder / name
        if p.is_file():
            return str(p)
    found = shutil.which("picotool")
    if not found:
        raise FileNotFoundError(f"picotool not found in {folder} or PATH")
    return found


def run(cmd: list, out) -> int:
    """Runs a command, streams its output (picotool progress uses \\r) to out(str). Returns exit code."""
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, creationflags=NO_WINDOW)
    line = b""
    while True:
        ch = p.stdout.read(1)
        if not ch:
            break
        if ch in (b"\n", b"\r"):
            if line.strip():
                out(line.decode(errors="replace"), ch == b"\r")
            line = b""
        else:
            line += ch
    if line.strip():
        out(line.decode(errors="replace"), False)
    return p.wait()


def log_has_data(path: Path) -> bool:
    data = path.read_bytes()
    return any(b != 0xFF for b in data)


def decode_log(bin_path: Path) -> Path:
    """Writes the decoded text next to the binary log (same as scripts/get-logs.ps1)."""
    txt = bin_path.with_suffix(".txt")
    old = sys.stdout
    with open(txt, "w", encoding="utf-8") as f:
        sys.stdout = f
        try:
            plog.main([str(bin_path)])
        finally:
            sys.stdout = old
    return txt


class App:
    def __init__(self, root: tk.Tk, folder: Path):
        self.root, self.folder = root, folder
        self.events = queue.Queue()
        self.busy = False
        try:
            self.picotool = find_picotool(folder)
        except FileNotFoundError as e:
            self.picotool = None
            messagebox.showerror("PicoPod Tool", str(e))

        root.title("PicoPod Tool")
        root.minsize(560, 380)
        tk.Label(root, justify="left", anchor="w", text=(
            "1. Hold the BOOTSEL button on the Pico and plug it into this computer.\n"
            "2. Choose an action. The Pico restarts by itself when done.")).pack(fill="x", padx=10, pady=(10, 4))
        self.status = tk.Label(root, anchor="w", font=("TkDefaultFont", 10, "bold"))
        self.status.pack(fill="x", padx=10)

        bar = tk.Frame(root)
        bar.pack(fill="x", padx=10, pady=8)
        self.buttons = [
            tk.Button(bar, text="Install PicoPod", command=lambda: self.start(self.install, "normal")),
            tk.Button(bar, text="Install PicoPod (with log)", command=lambda: self.start(self.install, "log")),
            tk.Button(bar, text="Save log...", command=self.ask_save_log),
            tk.Button(bar, text="Erase log", command=self.ask_erase_log),
        ]
        for b in self.buttons:
            b.pack(side="left", padx=(0, 6))

        self.text = scrolledtext.ScrolledText(root, height=14, state="disabled")
        self.text.pack(fill="both", expand=True, padx=10, pady=(0, 10))
        self.progress_line = False
        root.after(100, self.pump)
        root.after(200, self.poll_device)

    # --- output (thread safe via queue) -------------------------------------------------
    def out(self, s: str, progress: bool = False):
        self.events.put(("out", s, progress))

    def pump(self):
        while True:
            try:
                kind, *args = self.events.get_nowait()
            except queue.Empty:
                break
            if kind == "out":
                self.write(*args)
            elif kind == "done":
                self.busy = False
                self.set_buttons()
            elif kind == "status":
                self.status.config(text=args[0], fg=args[1])
        self.root.after(100, self.pump)

    def write(self, s: str, progress: bool):
        self.text.config(state="normal")
        if self.progress_line:                    # replace the previous progress line
            self.text.delete("end-2l", "end-1l")
        self.text.insert("end", s + "\n")
        self.progress_line = progress
        self.text.see("end")
        self.text.config(state="disabled")

    def set_buttons(self):
        state = "disabled" if self.busy or not self.picotool else "normal"
        for b in self.buttons:
            b.config(state=state)

    # --- device detection -----------------------------------------------------------------
    def poll_device(self):
        if not self.busy and self.picotool:
            threading.Thread(target=self.check_device, daemon=True).start()
        self.root.after(POLL_MS, self.poll_device)

    def check_device(self):
        r = subprocess.run([self.picotool, "info"], capture_output=True, creationflags=NO_WINDOW)
        if r.returncode == 0:
            self.events.put(("status", "Pico in BOOTSEL mode found.", "dark green"))
        else:
            self.events.put(("status", "No Pico in BOOTSEL mode found.", "firebrick"))

    # --- actions (run in a worker thread) ---------------------------------------------------
    def start(self, func, *args):
        if self.busy:
            return
        self.busy = True
        self.set_buttons()

        def worker():
            try:
                ok = func(*args)
                self.out("Done." if ok else "FAILED - see messages above.")
            except Exception as e:                # report everything, the window must stay usable
                self.out(f"FAILED: {e}")
            self.events.put(("done",))
        threading.Thread(target=worker, daemon=True).start()

    def pt(self, *args) -> bool:
        self.out("> picotool " + " ".join(args))
        return run([self.picotool, *args], self.out) == 0

    def save_log_to(self, path: Path) -> bool:
        if not self.pt("save", "-r", f"0x{LOG_START:08X}", f"0x{LOG_END:08X}", str(path)):
            return False
        if not log_has_data(path):
            self.out("The log is empty (flash log was off or erased).")
            return True
        self.out(f"Log saved: {path}")
        self.out(f"Readable text: {decode_log(path)}")
        return True

    def install(self, variant: str) -> bool:
        uf2 = self.folder / FW_FILES[variant]
        if not uf2.is_file():
            self.out(f"Missing file: {uf2}")
            return False
        if variant == "log":
            # Keep an existing log before erasing (same rule as scripts/flash.ps1 -Log).
            backup_dir = self.folder / "logs"
            backup_dir.mkdir(exist_ok=True)
            backup = backup_dir / f"picopod-log-{datetime.now():%Y%m%d-%H%M%S}.bin"
            if not self.save_log_to(backup):
                return False
            if not log_has_data(backup):
                backup.unlink()
            if not self.pt("erase", "-r", f"0x{LOG_START:08X}", f"0x{LOG_END:08X}"):
                return False
        return self.pt("load", "-v", "-x", str(uf2))

    def ask_save_log(self):
        name = f"picopod-log-{datetime.now():%Y%m%d-%H%M%S}.bin"
        path = filedialog.asksaveasfilename(title="Save PicoPod log", initialfile=name,
                                            defaultextension=".bin", filetypes=[("PicoPod log", "*.bin")])
        if path:
            self.start(lambda: self.save_log_to(Path(path)) and self.pt("reboot"))

    def ask_erase_log(self):
        if messagebox.askyesno("Erase log", "Erase the log on the Pico? Save it first if you still need it."):
            self.start(lambda: self.pt("erase", "-r", f"0x{LOG_START:08X}", f"0x{LOG_END:08X}")
                       and self.pt("reboot"))


def main(argv=None) -> int:
    argv = sys.argv[1:] if argv is None else argv
    root = tk.Tk()
    App(root, base_dir(argv))
    root.mainloop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
