"""Desktop interface for the Asphalt 4 game data preparer."""
from pathlib import Path
from queue import Empty, Queue
from threading import Thread
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

from prepare_asphalt4 import default_ffmpeg, prepare


class PreparationWindow:
    def __init__(self, root):
        self.root = root
        self.events = Queue()
        self.running = False
        root.title("Asphalt 4 3DS Game Data Preparer")
        root.minsize(590, 230)
        root.columnconfigure(0, weight=1)
        root.protocol("WM_DELETE_WINDOW", self.close)

        panel = ttk.Frame(root, padding=20)
        panel.grid(sticky="nsew")
        panel.columnconfigure(1, weight=1)
        self.ipa = tk.StringVar()
        self.output = tk.StringVar()
        self.status = tk.StringVar(value="Choose your iOS 1.3.8 IPA and an output folder.")
        self.inputs = []
        self.add_picker(panel, 0, "Game IPA", self.ipa, self.choose_ipa)
        self.add_picker(panel, 1, "Output folder", self.output, self.choose_output)

        self.start_button = ttk.Button(panel, text="Prepare game files", command=self.start)
        self.start_button.grid(row=2, column=1, sticky="w", pady=(12, 8))
        self.progress = ttk.Progressbar(panel, mode="indeterminate")
        self.progress.grid(row=3, columnspan=3, sticky="ew", pady=(4, 8))
        ttk.Label(panel, textvariable=self.status, wraplength=525).grid(
            row=4, columnspan=3, sticky="w"
        )

    def add_picker(self, panel, row, label, variable, command):
        ttk.Label(panel, text=label).grid(row=row, column=0, sticky="w", pady=6)
        entry = ttk.Entry(panel, textvariable=variable, width=48)
        entry.grid(row=row, column=1, sticky="ew", padx=10)
        browse = ttk.Button(panel, text="Browse…", command=command)
        browse.grid(row=row, column=2)
        self.inputs.extend((entry, browse))

    def choose_ipa(self):
        path = filedialog.askopenfilename(
            parent=self.root, title="Select Asphalt 4 IPA", filetypes=[("iOS game archive", "*.ipa")]
        )
        if path:
            self.ipa.set(path)

    def choose_output(self):
        path = filedialog.askdirectory(parent=self.root, title="Select the output folder")
        if path:
            self.output.set(path)

    def start(self):
        ipa = self.ipa.get().strip()
        output = self.output.get().strip()
        if not ipa or not Path(ipa).is_file() or not output or not Path(output).is_dir():
            messagebox.showerror(
                "Check your selections", "Choose an IPA file and an existing output folder.",
                parent=self.root,
            )
            return
        self.running = True
        self.set_controls("disabled")
        self.status.set("Verifying the game archive…")
        self.progress.start(12)
        Thread(target=self.worker, args=(Path(ipa), Path(output)), daemon=False).start()
        self.root.after(100, self.poll)

    def worker(self, ipa, output):
        try:
            destination = prepare(
                ipa, output, default_ffmpeg(),
                progress=lambda message: self.events.put(("progress", message)),
            )
        except Exception as error:
            self.events.put(("error", str(error)))
        else:
            self.events.put(("done", str(destination)))

    def poll(self):
        try:
            while True:
                event, message = self.events.get_nowait()
                if event == "progress":
                    self.status.set(message)
                    continue
                self.running = False
                self.progress.stop()
                self.set_controls("normal")
                if event == "done":
                    self.status.set(f"Ready: {message}")
                    messagebox.showinfo("Preparation complete", message, parent=self.root)
                else:
                    self.status.set("Preparation failed. Check the selections and try again.")
                    messagebox.showerror("Preparation failed", message, parent=self.root)
                return
        except Empty:
            self.root.after(100, self.poll)

    def set_controls(self, state):
        for widget in (*self.inputs, self.start_button):
            widget.configure(state=state)

    def close(self):
        if self.running:
            self.root.bell()
        else:
            self.root.destroy()


if __name__ == "__main__":
    root = tk.Tk()
    PreparationWindow(root)
    root.mainloop()
