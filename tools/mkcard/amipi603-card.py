# This Source Code Form is subject to the Mozilla Public License, v. 2.0.
# https://mozilla.org/MPL/2.0/
"""AmiPi603 Card Maker: choose the folder with your AmigaOS 4.1 ISO, Kickstart and updates, save the card image, done.
The image is written to the SD card with another program (Raspberry Pi Imager, balenaEtcher).

The release files and the pinned Raspberry Pi and Wi-Fi firmware come with the program (data/), so no download
is needed. The card itself is built by amipi603-mkcard.py, unchanged.
"""
import contextlib
import importlib.util
import os
from pathlib import Path
import queue
import shutil
import sys
import tempfile
import threading
import webbrowser

HERE = Path(getattr(sys, '_MEIPASS', Path(__file__).resolve().parent))
sys.path.insert(0, str(HERE))
import find_inputs                        # noqa: E402
# The engine's own modules, imported here so that a frozen build includes them.
import firmware_fetch, iso9660, lha, os4_install, os4_updates, rdb_order, wifi_container  # noqa: E401,E402,F401

WORK_SIZES = (('No Work partition', 0), ('Work 2 GB', 2048), ('Work 8 GB', 8192), ('Work 16 GB', 16384))
SYSTEM_MB = 2048
APP = 'AmiPi603 Card Maker'


GITHUB = 'https://github.com/itk80/AmiPi603'
# Colours of the AmiPi603 logo on its dark background
BG, PANEL, LINE, FIELD = '#0F172A', '#1E293B', '#334155', '#0B1220'
TEXT, MUTED, CYAN, BLUE, AMBER, ROSE = '#F8FAFC', '#94A3B8', '#38BDF8', '#0EA5E9', '#F59E0B', '#F43F5E'


def version():
    try:
        return (data_dir() / 'VERSION').read_text().strip()
    except OSError:
        return 'dev'


def ui_style(root, ttk):
    """One dark theme on every platform (clam draws the same widgets on macOS, Windows and Linux)."""
    import tkinter.font as tkfont
    base = tkfont.nametofont('TkDefaultFont')
    family = base.actual('family')
    size = 13 if sys.platform == 'darwin' else 10
    base.configure(size=size)
    fonts = {'title': (family, size + 2, 'bold'), 'small': (family, size - 2), 'bold': (family, size, 'bold'),
             'logo': (family, size + 14, 'bold'), 'mono': ('Menlo' if sys.platform == 'darwin' else 'Consolas', size - 3)}
    style = ttk.Style(root)
    style.theme_use('clam')
    style.configure('.', background=BG, foreground=TEXT, bordercolor=LINE, lightcolor=PANEL, darkcolor=PANEL,
                    troughcolor=LINE, focuscolor=CYAN, selectbackground=BLUE, selectforeground=TEXT,
                    fieldbackground=FIELD, insertcolor=TEXT, arrowcolor=CYAN)
    style.configure('TFrame', background=BG)
    style.configure('Panel.TFrame', background=PANEL)
    style.configure('TLabel', background=BG, foreground=TEXT)
    for name, fg, font in (('Panel', TEXT, None), ('PanelMuted', MUTED, fonts['small']), ('PanelWarn', AMBER, fonts['small']), ('Title', TEXT, fonts['title']),
                           ('Ok', CYAN, fonts['bold']), ('Warn', AMBER, fonts['bold']), ('Bad', ROSE, fonts['bold']),
                           ('Off', MUTED, fonts['bold'])):
        style.configure(name + '.TLabel', background=PANEL, foreground=fg, **({'font': font} if font else {}))
    style.configure('Hint.TLabel', background=PANEL, foreground=MUTED)
    style.configure('Badge.TLabel', background=CYAN, foreground=BG, font=fonts['bold'], padding=(4, 0))
    style.configure('Muted.TLabel', foreground=MUTED)
    style.configure('Status.TLabel', foreground=MUTED)
    style.configure('Foot.TLabel', foreground=MUTED, font=fonts['small'])
    style.configure('FootLink.TLabel', foreground=CYAN, font=(family, size - 2, 'underline'))
    style.configure('Version.TLabel', foreground=MUTED)
    style.configure('Link.TLabel', foreground=CYAN, font=(family, size, 'underline'))
    style.configure('Logo.TLabel', foreground=TEXT, font=fonts['logo'])
    style.configure('TButton', background=LINE, foreground=TEXT, borderwidth=0, padding=(14, 6), focusthickness=0)
    style.map('TButton', background=[('active', '#475569'), ('disabled', PANEL)], foreground=[('disabled', MUTED)])
    style.configure('Accent.TButton', background=CYAN, foreground=BG, font=fonts['bold'], padding=(26, 9))
    style.map('Accent.TButton', background=[('active', BLUE), ('disabled', LINE)], foreground=[('disabled', MUTED)])
    style.configure('TCombobox', fieldbackground=FIELD, background=LINE, foreground=TEXT, padding=5, arrowsize=14)
    style.map('TCombobox', fieldbackground=[('readonly', FIELD)], foreground=[('readonly', TEXT)],
              selectbackground=[('readonly', FIELD)], selectforeground=[('readonly', TEXT)])
    root.option_add('*TCombobox*Listbox.background', FIELD)
    root.option_add('*TCombobox*Listbox.foreground', TEXT)
    root.option_add('*TCombobox*Listbox.selectBackground', BLUE)
    root.option_add('*TCombobox*Listbox.font', base)
    style.configure('TEntry', fieldbackground=FIELD, foreground=TEXT, padding=5)
    style.map('TEntry', fieldbackground=[('disabled', PANEL)], foreground=[('disabled', MUTED)])
    style.configure('TRadiobutton', background=PANEL, foreground=TEXT, indicatorbackground=FIELD, indicatorforeground=CYAN)
    style.map('TRadiobutton', background=[('active', PANEL)], indicatorbackground=[('selected', CYAN)])
    style.configure('Accent.Horizontal.TProgressbar', background=CYAN, troughcolor=PANEL, bordercolor=PANEL,
                    lightcolor=CYAN, darkcolor=CYAN, thickness=8)
    return fonts


def data_dir():
    return Path(os.environ.get('AMIPI603_DATA') or HERE / 'data')


def engine():
    spec = importlib.util.spec_from_file_location('mkcard', HERE / 'amipi603-mkcard.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def build_argv(iso, kickstart, region, output, work_mb, updates):
    """Engine arguments: bundled artifacts and firmware, offline, updates in installation order."""
    data = data_dir()
    argv = ['--iso', str(iso), '--kickstart', str(kickstart), '--artifacts', str(data / region),
            '--output', str(output), '--firmware-dir', str(data / 'firmware'), '--offline',
            '--system-mb', str(SYSTEM_MB), '--install-mb', str(work_mb)]
    for number in sorted(updates):
        argv += ['--update', str(updates[number])]
    return argv


class Writer:
    """File-like sink for the engine's prints, forwarded to the window."""
    def __init__(self, events):
        self.events = events

    def write(self, text):
        if text.strip():
            self.events.put(('log', text.rstrip()))
        return len(text)

    def flush(self):
        pass


def run_engine(argv, wifi, events):
    out = Writer(events)
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
        try:
            engine().main(argv, wifi=wifi)
        except SystemExit as stop:
            if stop.code:
                raise ValueError('the card image could not be built (see the messages above)') from None


def main(start_folder=None):
    import tkinter as tk
    from tkinter import filedialog, messagebox, ttk

    root = tk.Tk()
    root.title(APP)
    root.resizable(False, False)
    events = queue.Queue()
    state = {'found': None, 'busy': False}
    ui = ui_style(root, ttk)
    root.configure(background=BG)

    assets = data_dir() / 'assets'
    images = {}
    for name in ('banner', 'icon'):
        try:
            images[name] = tk.PhotoImage(file=str(assets / (name + '.png')))
        except tk.TclError:
            pass
    if 'icon' in images:
        root.iconphoto(True, images['icon'])

    # One grid for every block: node | label | field | button, the same widths in each step.
    EDGE, INNER = 24, 18
    COLS = ((0, 34, 0), (1, 128, 0), (2, 380, 1), (3, 132, 0))

    def columns(frame):
        for index, size, weight in COLS:
            frame.columnconfigure(index, minsize=size, weight=weight)

    root.columnconfigure(0, weight=1)

    # Header: logo left; version and project page right, on the same right edge as the steps
    head = ttk.Frame(root, padding=(EDGE, 20, EDGE, 4))
    head.grid(row=0, column=0, sticky='ew')
    head.columnconfigure(1, weight=1)
    if 'banner' in images:
        ttk.Label(head, image=images['banner']).grid(row=0, column=0, rowspan=2, sticky='w')
    else:
        ttk.Label(head, text='AmiPi603', style='Logo.TLabel').grid(row=0, column=0, rowspan=2, sticky='w')
    ttk.Label(head, text='Card Maker ' + version(), style='Version.TLabel').grid(row=0, column=2, sticky='se')
    link = ttk.Label(head, text=GITHUB.replace('https://', ''), style='Link.TLabel', cursor='hand2')
    link.grid(row=1, column=2, sticky='ne')
    link.bind('<Button-1>', lambda _: webbrowser.open(GITHUB))
    ttk.Label(root, text='Makes the SD card that runs AmigaOS 4.1 on an Amiga 1200 with a PiStorm32-lite and a Raspberry Pi 4.',
              style='Muted.TLabel', padding=(EDGE, 6, EDGE, 10)).grid(row=1, column=0, sticky='w')

    body = ttk.Frame(root, padding=(EDGE, 0, EDGE, 0))
    body.grid(row=2, column=0, sticky='ew')
    body.columnconfigure(0, weight=1)
    nodes = {}

    def step(row, number, title):
        frame = ttk.Frame(body, style='Panel.TFrame', padding=INNER)
        frame.grid(row=row, column=0, sticky='ew', pady=(0, 10))
        columns(frame)
        node = tk.Canvas(frame, width=26, height=26, background=PANEL, highlightthickness=0)
        node.grid(row=0, column=0, sticky='w')
        nodes[number] = node
        draw_node(number, False)
        ttk.Label(frame, text=title, style='Title.TLabel').grid(row=0, column=1, columnspan=3, sticky='w')
        return frame

    def draw_node(number, done):
        node = nodes[number]
        node.delete('all')
        node.create_oval(2, 2, 24, 24, outline=CYAN, width=2, fill=CYAN if done else PANEL)
        node.create_text(13, 13, text=str(number), fill=BG if done else CYAN, font=ui['bold'])

    def label(frame, row, text):
        ttk.Label(frame, text=text, style='Panel.TLabel').grid(row=row, column=1, sticky='w', pady=4)

    def mark(frame, row):
        widget = ttk.Label(frame, text='', style='Off.TLabel')
        widget.grid(row=row, column=0, sticky='w', pady=4)
        return widget

    def set_mark(widget, kind):
        widget.configure(text={'ok': '✓', 'bad': '✗', 'warn': '!', 'off': ''}[kind],
                         style={'ok': 'Ok.TLabel', 'bad': 'Bad.TLabel', 'warn': 'Warn.TLabel', 'off': 'Off.TLabel'}[kind])

    # 1. Files
    p1 = step(0, 1, 'Your AmigaOS files')
    folder = tk.StringVar(value='Put your AmigaOS 4.1 FE Classic ISO, your Kickstart ROM and any official updates in one folder.')
    ttk.Label(p1, textvariable=folder, style='Hint.TLabel', wraplength=380).grid(row=1, column=1, columnspan=2, sticky='w', pady=(10, 8))
    iso_box = ttk.Combobox(p1, state='readonly', width=10)
    kick_box = ttk.Combobox(p1, state='readonly', width=10)
    kick_note, updates = tk.StringVar(value=''), tk.StringVar(value='Optional')
    marks = {key: mark(p1, row) for key, row in (('iso', 2), ('kick', 3), ('upd', 5))}
    label(p1, 2, 'AmigaOS ISO')
    iso_box.grid(row=2, column=2, columnspan=2, sticky='ew', pady=4)
    label(p1, 3, 'Kickstart')
    kick_box.grid(row=3, column=2, columnspan=2, sticky='ew', pady=4)
    note = ttk.Label(p1, textvariable=kick_note, style='PanelMuted.TLabel')
    note.grid(row=4, column=2, columnspan=2, sticky='w', pady=(0, 4))
    note.grid_remove()
    label(p1, 5, 'Updates')
    ttk.Label(p1, textvariable=updates, style='Panel.TLabel').grid(row=5, column=2, columnspan=2, sticky='w', pady=4)

    def choose_folder(path=None):
        path = path or filedialog.askdirectory(title='Folder with your AmigaOS files')
        if not path:
            return
        folder.set(path)
        try:
            found = find_inputs.scan(path)
        except OSError as error:
            messagebox.showerror(APP, str(error))
            return
        state['found'] = found
        iso_box['values'] = [p.name for p in found['iso']] or ['No ISO here: add your AmigaOS 4.1 FE Classic ISO']
        iso_box.current(0)
        set_mark(marks['iso'], 'ok' if found['iso'] else 'bad')
        kick_box['values'] = [p.name for p, _, _ in found['kickstart']] or ['No Kickstart here: add a 512 KB Kickstart 3.1 ROM file']
        kick_box.current(0)
        kick_state()
        text = ', '.join('Update %d' % n for n in sorted(found['updates'])) or 'None found (optional)'
        odd = [p.name for p in found['unknown_lha'] if 'update' in p.name.lower()]
        if odd:
            text += '. Not a supported update: ' + ', '.join(odd)
        updates.set(text)
        set_mark(marks['upd'], 'warn' if odd else 'ok' if found['updates'] else 'off')
        refresh_ready()

    def kick_state(_=None):
        found = state['found']
        if not found or not found['kickstart']:
            set_mark(marks['kick'], 'bad')
            note.grid_remove()
            return
        _, version_, text = found['kickstart'][kick_box.current()]
        tested = text in find_inputs.TESTED.values()
        set_mark(marks['kick'], 'ok' if tested else 'warn')
        kick_note.set('The Kickstart 3.1 A1200 ROM this card was tested with' if tested else
                      'Kickstart %d.%d: not the tested A1200 ROM, the card may not start' % version_)
        note.configure(style='PanelMuted.TLabel' if tested else 'PanelWarn.TLabel')
        note.grid()

    kick_box.bind('<<ComboboxSelected>>', kick_state)
    ttk.Button(p1, text='Choose folder…', command=choose_folder).grid(row=1, column=3, sticky='e', pady=(10, 8))

    # 2. Settings
    p2 = step(1, 2, 'Settings')
    region, network = tk.StringVar(value='pal'), tk.StringVar(value='ethernet')
    label(p2, 1, 'Amiga video')
    choice = ttk.Frame(p2, style='Panel.TFrame')
    choice.grid(row=1, column=2, columnspan=2, sticky='w', pady=(10, 4))
    p2.grid_slaves(row=1, column=1)[0].grid_configure(pady=(10, 4))
    ttk.Radiobutton(choice, text='PAL (Europe)', variable=region, value='pal').pack(side='left', padx=(0, 20))
    ttk.Radiobutton(choice, text='NTSC (America, Japan)', variable=region, value='ntsc').pack(side='left')
    label(p2, 2, 'Work partition')
    work = ttk.Combobox(p2, state='readonly', values=[name for name, _ in WORK_SIZES], width=18)
    work.current(1)
    work.grid(row=2, column=2, sticky='w', pady=4)
    label(p2, 3, 'Network')
    choice = ttk.Frame(p2, style='Panel.TFrame')
    choice.grid(row=3, column=2, columnspan=2, sticky='w', pady=4)
    ttk.Radiobutton(choice, text='Ethernet cable', variable=network, value='ethernet', command=lambda: wifi_state()).pack(side='left', padx=(0, 20))
    ttk.Radiobutton(choice, text='Wi-Fi', variable=network, value='wifi', command=lambda: wifi_state()).pack(side='left')
    ssid, psk = tk.StringVar(), tk.StringVar()
    wifi_rows = []
    for row, text, var, secret in ((4, 'Wi-Fi name', ssid, False), (5, 'Wi-Fi password', psk, True)):
        name = ttk.Label(p2, text=text, style='Panel.TLabel')
        entry = ttk.Entry(p2, textvariable=var, width=10, show='•' if secret else '')
        name.grid(row=row, column=1, sticky='w', pady=4)
        entry.grid(row=row, column=2, sticky='ew', pady=4)
        wifi_rows += [name, entry]
        var.trace_add('write', lambda *_: refresh_ready())

    def wifi_state():
        for widget in wifi_rows:
            (widget.grid if network.get() == 'wifi' else widget.grid_remove)()
        refresh_ready()

    # 3. Card
    p3 = step(2, 3, 'Card image')
    ttk.Label(p3, text='The card is saved as an image file (.img). Write it to the SD card with Raspberry Pi Imager '
              'or balenaEtcher.', style='PanelMuted.TLabel').grid(row=1, column=1, columnspan=3, sticky='w', pady=(10, 4))

    # Action, progress, details: the same outer edges as the steps
    act = ttk.Frame(root, padding=(EDGE, 4, EDGE, 0))
    act.grid(row=3, column=0, sticky='ew')
    act.columnconfigure(0, weight=1)
    status = tk.StringVar(value='')
    ttk.Label(act, textvariable=status, style='Status.TLabel').grid(row=0, column=0, sticky='w')
    go = ttk.Button(act, text='Create image', style='Accent.TButton')
    go.grid(row=0, column=1, sticky='e')
    bar = ttk.Progressbar(act, mode='determinate', style='Accent.Horizontal.TProgressbar')
    bar.grid(row=1, column=0, columnspan=2, sticky='ew', pady=(12, 0))
    bar.grid_remove()           # shown while a card is made

    details = ttk.Frame(root, padding=(EDGE, 8, EDGE, 0))
    details.grid(row=4, column=0, sticky='ew')
    details.columnconfigure(0, weight=1)
    text = tk.Text(details, height=7, width=10, state='disabled', font=ui['mono'], background=FIELD, foreground=MUTED,
                   relief='flat', highlightthickness=1, highlightbackground=LINE, borderwidth=8)
    toggle = ttk.Label(details, text='Show details', style='Link.TLabel', cursor='hand2')
    toggle.grid(row=0, column=0, sticky='w')

    def flip(_=None):
        if text.winfo_ismapped():
            text.grid_remove()
            toggle.configure(text='Show details')
        else:
            text.grid(row=1, column=0, sticky='ew', pady=(6, 0))
            toggle.configure(text='Hide details')
    toggle.bind('<Button-1>', flip)

    # Footer: the projects AmiPi603 is built on, then the licence and where the user's files stay
    foot = ttk.Frame(root, padding=(EDGE, 14, EDGE, 18))
    foot.grid(row=5, column=0, sticky='w')
    parts = (('Built on ', None), ('Emu68', 'https://github.com/michalsc/Emu68'), (' by Michal Schulz and ', None),
             ('PiStorm', 'https://github.com/captain-amygdala/pistorm'), (' by Claude Schwarz.', None))
    line = ttk.Frame(foot)
    line.grid(row=0, column=0, sticky='w')
    for words, url in parts:
        piece = ttk.Label(line, text=words, style='FootLink.TLabel' if url else 'Foot.TLabel', cursor='hand2' if url else '')
        piece.pack(side='left')
        if url:
            piece.bind('<Button-1>', lambda _, url=url: webbrowser.open(url))
    ttk.Label(foot, text='AmiPi603 is free software under the MPL-2.0. Your AmigaOS and Kickstart files stay on this computer.',
              style='Foot.TLabel').grid(row=1, column=0, sticky='w', pady=(4, 0))

    def log(line):
        text.configure(state='normal')
        text.insert('end', line + '\n')
        text.see('end')
        text.configure(state='disabled')

    def inputs():
        found = state['found']
        if not found or not found['iso'] or not found['kickstart']:
            return None
        return found['iso'][iso_box.current()], found['kickstart'][kick_box.current()][0]

    def refresh_ready():
        go.configure(state='normal' if inputs() and not state['busy'] else 'disabled')
        # A step is filled once it and every step before it are complete
        done = [bool(inputs()), network.get() == 'ethernet' or bool(ssid.get() and psk.get()), True]
        for number in (1, 2, 3):
            draw_node(number, all(done[:number]))

    def start():
        chosen = inputs()
        if not chosen:
            return
        wifi = (ssid.get(), psk.get()) if network.get() == 'wifi' else None
        if wifi:
            try:
                engine().check_wifi(*wifi)
            except ValueError as error:
                messagebox.showerror(APP, str(error))
                return
        work_mb = WORK_SIZES[work.current()][1]
        need = (SYSTEM_MB + work_mb + 128) << 20
        target = filedialog.asksaveasfilename(title='Save the card image', defaultextension='.img',
                                              initialfile='AmiPi603-card.img')
        if not target:
            return
        work_dir = tempfile.mkdtemp(prefix='amipi603-card-')
        # The engine holds the Amiga partition and the whole card image at once, plus the unpacked ISO.
        space = 2 * need + (2 << 30)
        if shutil.disk_usage(work_dir).free < space:
            shutil.rmtree(work_dir, ignore_errors=True)
            messagebox.showerror(APP, 'Not enough free space on this computer: about %.0f GB needed while building.\n'
                                 'Choose a smaller Work partition or free some space.' % (space / 1e9))
            return
        state['busy'] = True
        bar.grid()
        refresh_ready()
        bar.configure(mode='indeterminate')
        bar.start(12)
        status.set('Building the card image (a few minutes)…')
        image = os.path.join(work_dir, 'card.img')
        argv = build_argv(chosen[0], chosen[1], region.get(), image, work_mb, state['found']['updates'])

        def job():
            try:
                run_engine(argv, wifi, events)
                shutil.move(image, target)
                events.put(('done', 'Image saved: %s\nWrite it to an SD card with Raspberry Pi Imager or balenaEtcher.' % target))
            except Exception as error:      # shown to the user; the temporary files are removed below
                events.put(('error', str(error)))
            finally:
                shutil.rmtree(work_dir, ignore_errors=True)
        threading.Thread(target=job, daemon=True).start()

    go.configure(command=start)

    def pump():
        while True:
            try:
                event = events.get_nowait()
            except queue.Empty:
                break
            kind = event[0]
            if kind == 'log':
                log(event[1])
            elif kind in ('done', 'error'):
                bar.stop()
                bar.configure(mode='determinate', value=100 if kind == 'done' else 0)
                state['busy'] = False
                refresh_ready()
                status.set('Done.' if kind == 'done' else 'Failed.')
                (messagebox.showinfo if kind == 'done' else messagebox.showerror)(APP, event[1])
        root.after(100, pump)

    wifi_state()
    if start_folder:
        choose_folder(start_folder)   # a folder given on the command line or dropped on the program
    pump()
    root.mainloop()


if __name__ == '__main__':
    if len(sys.argv) == 4 and sys.argv[1] == '--selftest':
        # Release check of a frozen build: the bundled engine, data and folder scan, without a window.
        found = find_inputs.scan(sys.argv[2])
        events = queue.Queue()
        try:
            run_engine(build_argv(found['iso'][0], found['kickstart'][0][0], 'pal', sys.argv[3], 0, found['updates']), None, events)
        finally:
            while not events.empty():
                print(events.get()[1])
    else:
        main(sys.argv[1] if len(sys.argv) == 2 and os.path.isdir(sys.argv[1]) else None)
