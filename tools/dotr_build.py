#!/usr/bin/env python3
"""DotR-PC builder: from your own disc image to a game folder, in a window or from the command line.

    python3 tools/dotr_build.py                                   the window (when there is a display)
    python3 tools/dotr_build.py --iso game.iso --out DotR-PC [--mod fusion_tint ...] [--accept-microsoft-license]
    python3 tools/dotr_build.py --iso game.iso --verify           only check the disc image
    python3 tools/dotr_build.py --out DotR-PC --mods-only --mod battle_flip    change the mods of a built game folder
    python3 tools/dotr_build.py --list-mods

It needs Python 3.8+ and either Docker/Podman (the build runs in a container, tools/build/Containerfile, made on
this machine the first time) or, on Linux, a few system packages (--engine native: the same toolchain installed in
~/.local/share/dotr-build). Both have the decompilation's compilers, clang-cl and the Windows SDK.
The first build takes long (the container, the decompilation, the port generator); later ones redo only what changed.
Mods are switched in DotR-PC.ini (mods/README.md), so changing them needs no new build.

Debian 13 / Ubuntu 24.04 without a container: the tool lists the apt packages it is missing (python3-tk for the
window). Windows: Python from python.org and Docker Desktop or Podman Desktop (a native Windows build is not there
yet; WSL with Ubuntu can run the native Linux mode). The game is a Windows program: on Linux play it with Proton.
"""
import argparse
import hashlib
import os
import queue
import re
import shutil
import struct
import subprocess
import sys
import threading

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD_DIR = os.path.join(ROOT, 'tools', 'build')
SLUS = 'SLUS_205.15'
SLUS_SHA1 = 'bee9fc13d12ab2818822d905d820320fc6427f23'
GAME_EXE = 'Yu-Gi-Oh! The Duelists of the Roses.exe'
WORK_VOLUME = 'dotr-build-work'
STEPS = 7
MS_LICENSE_URL = 'https://go.microsoft.com/fwlink/?LinkId=2086102'


# ---------------------------------------------------------------- the disc image

def iso_find(f, path):
    """(offset, size) of a file in an ISO9660 image, or None."""
    def read(lba, n):
        f.seek(lba * 2048)
        return f.read(n)
    pvd = read(16, 2048)
    if pvd[1:6] != b'CD001':
        return None
    lba, size = struct.unpack_from('<I', pvd, 158)[0], struct.unpack_from('<I', pvd, 166)[0]
    for part in path.upper().split('/'):
        data = read(lba, size)
        i, found = 0, None
        while i < len(data):
            n = data[i]
            if n == 0:
                i = (i // 2048 + 1) * 2048
                continue
            name = data[i + 33:i + 33 + data[i + 32]].decode('ascii', 'replace').split(';')[0]
            if name.upper() == part:
                found = struct.unpack_from('<I', data, i + 2)[0], struct.unpack_from('<I', data, i + 10)[0]
                break
            i += n
        if not found:
            return None
        lba, size = found
    return lba * 2048, size


def verify_iso(path):
    """(ok, message)"""
    if not path or not os.path.isfile(path):
        return False, 'No such file'
    try:
        with open(path, 'rb') as f:
            where = iso_find(f, SLUS)
            if not where:
                return False, 'Not the game disc (no %s on it, or not an .iso image)' % SLUS
            f.seek(where[0])
            digest = hashlib.sha1(f.read(where[1])).hexdigest()
    except OSError as e:
        return False, 'Cannot read it: %s' % e
    if digest != SLUS_SHA1:
        return False, '%s differs from the USA release (another region or version?)' % SLUS
    return True, 'USA disc (SLUS-20515): verified'


# ---------------------------------------------------------------- mods

def list_mods():
    """[(name, description)] from the table in mods/README.md"""
    mods = []
    try:
        for line in open(os.path.join(ROOT, 'mods', 'README.md'), encoding='utf-8'):
            m = re.match(r'\|\s*`([a-z0-9_]+)`\s*\|\s*(.*?)\s*\|\s*$', line)
            if m:
                mods.append((m.group(1), re.sub(r'\s+', ' ', m.group(2))))
    except OSError:
        pass
    return mods


def write_ini(out, iso=None, mods=None):
    """DotR-PC.ini next to the game: iso= and one mod_<name>= line per known mod; other lines kept."""
    path = os.path.join(out, 'DotR-PC.ini')
    lines = []
    if os.path.exists(path):
        lines = open(path, encoding='utf-8', errors='replace').read().splitlines()
    known = [m for m, _ in list_mods()]
    keep = [l for l in lines if not (iso and l.startswith('iso=')) and
            not (mods is not None and l.split('=')[0].strip() in ['mod_' + m for m in known])]
    if iso:
        keep.insert(0, 'iso=' + os.path.abspath(iso))
    if mods is not None:
        keep += ['mod_%s=%d' % (m, m in mods) for m in known]
    with open(path, 'w', encoding='utf-8', newline='\r\n') as f:
        f.write('\n'.join(keep) + '\n')
    return path


# ---------------------------------------------------------------- the container

NATIVE_HOME = os.path.join(os.path.expanduser('~'), '.local', 'share', 'dotr-build')
APT = ('build-essential texinfo bison flex libc6-i386 zlib1g-dev python3-venv git curl xz-utils rsync '
       'clang lld llvm cmake ninja-build')


def find_engine(prefer=None):
    """(name, exe): a container engine that answers, else native on Linux"""
    if prefer == 'native':
        return ('native', sys.executable) if sys.platform.startswith('linux') else (None, None)
    for e in ([prefer] if prefer else ['podman', 'docker']):
        exe = shutil.which(e)
        if exe and (prefer or not engine_problem(exe)):
            return e, exe
    if not prefer and sys.platform.startswith('linux'):
        return 'native', sys.executable
    return None, None


def llvm_bin():
    """the newest LLVM with clang-cl (PATH, else /usr/lib/llvm-<n>/bin)"""
    if shutil.which('clang-cl'):
        return os.path.dirname(shutil.which('clang-cl'))
    import glob
    dirs = sorted(glob.glob('/usr/lib/llvm-*/bin'), key=lambda d: int(re.sub(r'\D', '', d) or 0))
    dirs = [d for d in dirs if os.path.exists(os.path.join(d, 'clang'))]   # clang-cl is clang under another name
    return dirs[-1] if dirs else None


def native_missing():
    """what the native build lacks, as apt advice (None when all is there)"""
    miss = [c for c in ('gcc', 'make', 'bison', 'flex', 'makeinfo', 'git', 'curl', 'rsync', 'cmake', 'ninja', 'xz')
            if not shutil.which(c)]
    if not os.path.exists('/lib/ld-linux.so.2'):
        miss.append('32-bit libc')
    try:
        import ensurepip  # noqa: F401  (python3-venv)
    except ImportError:
        miss.append('python3-venv')
    lb = llvm_bin()
    if not lb or not all(os.path.exists(os.path.join(lb, t)) for t in ('lld-link', 'llvm-rc', 'clang')):
        miss.append('clang-cl/lld-link/llvm-rc')
    else:
        v = subprocess.run([os.path.join(lb, 'clang'), '--version'], capture_output=True, text=True).stdout
        m = re.search(r'version (\d+)', v)
        if m and int(m.group(1)) < 23:
            miss.append('clang 23 (this is clang %s, too old for the port\'s SSE2 code; get 23 from apt.llvm.org: '
                        'wget https://apt.llvm.org/llvm.sh && sudo bash llvm.sh 23)' % m.group(1))
    if not miss:
        return None
    return 'Missing: %s.\nInstall with: sudo apt install %s' % (', '.join(miss), APT)


def engine_problem(exe):
    """None when the engine answers, else what to do"""
    try:
        r = subprocess.run([exe, 'info'], capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired) as e:
        return str(e)
    if r.returncode:
        return (r.stderr.strip().splitlines() or ['no answer'])[-1] + \
            ('\n(Is Docker Desktop / Podman running? On Windows start it first; podman: podman machine start)'
             if os.name == 'nt' else '')
    return None


def image_tag():
    h = hashlib.sha1()
    for fn in sorted(os.listdir(BUILD_DIR)):
        if fn in ('Containerfile', 'inside.sh', 'clangcl-x86.cmake'):
            h.update(open(os.path.join(BUILD_DIR, fn), 'rb').read())
    return 'dotr-build:' + h.hexdigest()[:12]


def image_exists(exe, tag):
    return subprocess.run([exe, 'image', 'inspect', tag], capture_output=True).returncode == 0


def run_stream(cmd, log, env=None):
    """run cmd, passing each output line to log(line); returns the exit code"""
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace', bufsize=1,
                         env=env)
    for line in p.stdout:
        log(line.rstrip('\n'))
    return p.wait()


def build(iso, out, mods, engine=None, accept_license=False, dev=False, log=print, jobs=None):
    """the whole build; returns (ok, message)"""
    ok, msg = verify_iso(iso)
    log('Disc image: ' + msg)
    if not ok:
        return False, msg
    name, exe = find_engine(engine)
    if not exe:
        return False, ('Docker or Podman is needed here (Windows: Docker Desktop or Podman Desktop; a native Windows '
                       'build is not there yet). On Linux the tool can also build without them (--engine native).')
    log('Building with: %s' % name)
    if name == 'native':
        return build_native(iso, out, mods, accept_license, dev, log, jobs)
    problem = engine_problem(exe)
    if problem:
        return False, '%s does not answer: %s' % (name, problem)
    tag = image_tag()
    if not image_exists(exe, tag):
        if not accept_license:
            return False, ('The first build makes the build container, which downloads Microsoft\'s Windows SDK. '
                           'Accept its licence terms (%s): tick the box, or pass --accept-microsoft-license.'
                           % MS_LICENSE_URL)
        log('=== [0/%d] Making the build container (once; it downloads the compilers and the Windows SDK, '
            'about 2 GB)' % STEPS)
        if run_stream([exe, 'build', '--build-arg', 'ACCEPT_MICROSOFT_LICENSE=yes', '-t', tag,
                       '-f', os.path.join(BUILD_DIR, 'Containerfile'), BUILD_DIR], log):
            return False, 'Making the build container failed (see above)'
    os.makedirs(out, exist_ok=True)
    selinux = ',relabel=shared' if name == 'podman' and sys.platform.startswith('linux') else ''
    cmd = [exe, 'run', '--rm',
           '--mount', 'type=bind,source=%s,target=/src,readonly%s' % (ROOT, selinux),
           '--mount', 'type=bind,source=%s,target=/iso/dotr.iso,readonly%s' % (os.path.abspath(iso), selinux),
           '--mount', 'type=bind,source=%s,target=/out%s' % (os.path.abspath(out), selinux),
           '--mount', 'type=volume,source=%s,target=/work' % WORK_VOLUME,
           '-e', 'DOTR_DEV=%s' % ('ON' if dev else 'OFF')]
    if jobs:
        cmd += ['-e', 'DOTR_JOBS=%d' % jobs]
    if name == 'docker' and hasattr(os, 'getuid'):
        cmd += ['--user', '%d:%d' % (os.getuid(), os.getgid())]   # the files in the game folder are yours
    if run_stream(cmd + [tag], log):
        return False, 'The build failed (see the log above)'
    return finish(iso, out, mods, log)


def build_native(iso, out, mods, accept_license, dev, log, jobs):
    miss = native_missing()
    if miss:
        return False, miss
    prefix = os.path.join(NATIVE_HOME, 'toolchain')
    if not os.path.exists(os.path.join(prefix, 'winsdk', '.done')) and not accept_license:
        return False, ('The first build downloads Microsoft\'s Windows SDK. Accept its licence terms (%s): tick the '
                       'box, or pass --accept-microsoft-license.' % MS_LICENSE_URL)
    log('=== [0/%d] Installing the toolchain in %s (once)' % (STEPS, prefix))
    if run_stream(['bash', os.path.join(BUILD_DIR, 'setup-toolchain.sh'), prefix] +
                  (['--accept-microsoft-license'] if accept_license else []), log):
        return False, 'Installing the toolchain failed (see above)'
    env = dict(os.environ, DOTR_SRC=ROOT, DOTR_ISO_PATH=os.path.abspath(iso), DOTR_WORK=os.path.join(NATIVE_HOME, 'work'),
               DOTR_OUT=os.path.abspath(out), DOTR_PREFIX=prefix, DOTR_DEV='ON' if dev else 'OFF')
    if jobs:
        env['DOTR_JOBS'] = str(jobs)
    if run_stream(['bash', os.path.join(BUILD_DIR, 'inside.sh')], log, env):
        return False, 'The build failed (see the log above)'
    return finish(iso, out, mods, log)


def finish(iso, out, mods, log):
    write_ini(out, iso, mods)
    log('DotR-PC.ini: iso and mods written')
    hint = '' if os.name == 'nt' else ' (on Linux: add it to Steam as a non-Steam game and force Proton, or use Wine)'
    return True, 'Done: %s%s' % (os.path.join(out, GAME_EXE), hint)


# ---------------------------------------------------------------- the window

def gui():
    import tkinter as tk
    from tkinter import ttk, filedialog, scrolledtext

    win = tk.Tk()
    win.title('DotR-PC builder')
    win.minsize(640, 520)
    q = queue.Queue()
    state = {'busy': False, 'iso_ok': False}

    frm = ttk.Frame(win, padding=12)
    frm.pack(fill='both', expand=True)
    frm.columnconfigure(1, weight=1)

    iso_var = tk.StringVar()
    out_var = tk.StringVar(value=os.path.join(os.path.expanduser('~'), 'DotR-PC'))
    iso_status = tk.StringVar(value='Pick your disc image of the USA game (.iso)')

    def check_iso(*_):
        p = iso_var.get()
        if not p:
            return
        iso_status.set('Checking...')
        threading.Thread(target=lambda: q.put(('iso', verify_iso(p))), daemon=True).start()

    def pick_iso():
        p = filedialog.askopenfilename(title='Your disc image', filetypes=[('Disc image', '*.iso'), ('All', '*')])
        if p:
            iso_var.set(p)
            check_iso()

    def pick_out():
        p = filedialog.askdirectory(title='Game folder', initialdir=os.path.dirname(out_var.get()))
        if p:
            out_var.set(p)

    ttk.Label(frm, text='Disc image').grid(row=0, column=0, sticky='w')
    ttk.Entry(frm, textvariable=iso_var).grid(row=0, column=1, sticky='ew', padx=6)
    ttk.Button(frm, text='Browse...', command=pick_iso).grid(row=0, column=2)
    iso_lbl = ttk.Label(frm, textvariable=iso_status)
    iso_lbl.grid(row=1, column=1, columnspan=2, sticky='w', padx=6, pady=(0, 8))
    ttk.Label(frm, text='Game folder').grid(row=2, column=0, sticky='w')
    ttk.Entry(frm, textvariable=out_var).grid(row=2, column=1, sticky='ew', padx=6)
    ttk.Button(frm, text='Browse...', command=pick_out).grid(row=2, column=2)

    box = ttk.LabelFrame(frm, text='Mods (off = the game as on the PS2; changeable later without a new build)',
                         padding=8)
    box.grid(row=3, column=0, columnspan=3, sticky='ew', pady=10)
    mod_vars = {}
    for i, (m, desc) in enumerate(list_mods()):
        mod_vars[m] = tk.BooleanVar()
        ttk.Checkbutton(box, text=m, variable=mod_vars[m]).grid(row=i, column=0, sticky='nw')
        ttk.Label(box, text=desc, wraplength=470).grid(row=i, column=1, sticky='w', padx=8, pady=2)

    eng = ttk.Frame(frm)
    eng.grid(row=8, column=0, columnspan=3, sticky='w', pady=(6, 0))
    ttk.Label(eng, text='Build with').pack(side='left')
    engines = ['auto', 'podman', 'docker'] + (['native'] if sys.platform.startswith('linux') else [])
    eng_var = tk.StringVar(value='auto')
    ttk.Combobox(eng, textvariable=eng_var, values=engines, state='readonly', width=8).pack(side='left', padx=6)
    ttk.Label(eng, text='(auto: Docker/Podman when running, else this system\'s own tools on Linux)').pack(side='left')

    lic_var = tk.BooleanVar()
    lic = ttk.Checkbutton(frm, variable=lic_var, text='I accept the Microsoft Visual Studio / Windows SDK licence '
                          'terms (the first build downloads the Windows SDK)')
    lic.grid(row=4, column=0, columnspan=3, sticky='w')

    btns = ttk.Frame(frm)
    btns.grid(row=5, column=0, columnspan=3, sticky='ew', pady=8)
    build_btn = ttk.Button(btns, text='Build')
    mods_btn = ttk.Button(btns, text='Only save the mods')
    build_btn.pack(side='left')
    mods_btn.pack(side='left', padx=8)
    prog = ttk.Progressbar(btns, maximum=STEPS, length=220)
    prog.pack(side='right')
    step_var = tk.StringVar()
    ttk.Label(frm, textvariable=step_var).grid(row=6, column=0, columnspan=3, sticky='w')
    log = scrolledtext.ScrolledText(frm, height=12, font=('TkFixedFont', 9))
    log.grid(row=7, column=0, columnspan=3, sticky='nsew')
    frm.rowconfigure(7, weight=1)

    def chosen_mods():
        return [m for m, v in mod_vars.items() if v.get()]

    def set_busy(b):
        state['busy'] = b
        for w in (build_btn, mods_btn):
            w.state(['disabled'] if b else ['!disabled'])

    def do_build():
        if not state['iso_ok']:
            iso_status.set('Pick a verified disc image first')
            return
        set_busy(True)
        log.delete('1.0', 'end')
        prog['value'] = 0
        args = (iso_var.get(), out_var.get(), chosen_mods())
        kw = dict(engine=None if eng_var.get() == 'auto' else eng_var.get(), accept_license=lic_var.get(),
                  log=lambda l: q.put(('log', l)))
        threading.Thread(target=lambda: q.put(('done', build(*args, **kw))), daemon=True).start()

    def do_mods():
        try:
            p = write_ini(out_var.get(), iso_var.get() if state['iso_ok'] else None, chosen_mods())
            step_var.set('Saved: ' + p)
        except OSError as e:
            step_var.set('Cannot write the settings: %s' % e)

    build_btn['command'] = do_build
    mods_btn['command'] = do_mods

    def load_existing(*_):
        ini = os.path.join(out_var.get(), 'DotR-PC.ini')
        if os.path.exists(ini):
            for l in open(ini, encoding='utf-8', errors='replace'):
                k, _, v = l.strip().partition('=')
                if k.startswith('mod_') and k[4:] in mod_vars:
                    mod_vars[k[4:]].set(v.strip() not in ('', '0', 'off'))
                if k == 'iso' and not iso_var.get():
                    iso_var.set(v.strip())
                    check_iso()
    out_var.trace_add('write', load_existing)
    load_existing()

    def poll():
        try:
            while True:
                kind, val = q.get_nowait()
                if kind == 'iso':
                    state['iso_ok'] = val[0]
                    iso_status.set(('OK: ' if val[0] else 'Problem: ') + val[1])
                elif kind == 'log':
                    log.insert('end', val + '\n')
                    log.see('end')
                    m = re.match(r'=== \[(\d+)/\d+\] (.*)', val)
                    if m:
                        prog['value'] = int(m.group(1))
                        step_var.set(val[4:])
                elif kind == 'done':
                    set_busy(False)
                    step_var.set(val[1])
                    if val[0]:
                        prog['value'] = STEPS
        except queue.Empty:
            pass
        win.after(100, poll)
    poll()
    win.mainloop()


# ---------------------------------------------------------------- command line

def main():
    ap = argparse.ArgumentParser(description='Build DotR-PC from your own disc image (window when run without '
                                 'arguments).')
    ap.add_argument('--iso', help='your disc image of the USA game')
    ap.add_argument('--out', help='the game folder to make (or whose mods to change)')
    ap.add_argument('--mod', action='append', default=[], metavar='NAME', help='turn a mod on (repeatable)')
    ap.add_argument('--list-mods', action='store_true', help='show the mods')
    ap.add_argument('--verify', action='store_true', help='only check the disc image')
    ap.add_argument('--mods-only', action='store_true', help='only write the mods into OUT/DotR-PC.ini')
    ap.add_argument('--engine', choices=['podman', 'docker', 'native'],
                    help='podman/docker: build in a container; native: on this Linux system (default: a container '
                         'engine that answers, else native)')
    ap.add_argument('--accept-microsoft-license', action='store_true',
                    help='accept the Visual Studio / Windows SDK licence terms (%s), needed once' % MS_LICENSE_URL)
    ap.add_argument('--dev', action='store_true', help='keep the developer switches and the console DotR.exe')
    ap.add_argument('--jobs', type=int, help='parallel compile jobs (default: all cores)')
    ap.add_argument('--gui', action='store_true', help='open the window')
    a = ap.parse_args()

    if a.gui or len(sys.argv) == 1:
        try:
            return gui()
        except Exception as e:   # no tkinter, or no display
            if a.gui:
                sys.exit('No window possible (%s). Debian: sudo apt install python3-tk' % e)
            ap.print_help()
            print('\n(no window: %s)' % e)
            return
    known = [m for m, _ in list_mods()]
    if a.list_mods:
        for m, d in list_mods():
            print('%-16s %s' % (m, d))
        return
    bad = [m for m in a.mod if m not in known]
    if bad:
        sys.exit('Unknown mod %s (--list-mods shows them)' % ', '.join(bad))
    if a.verify:
        ok, msg = verify_iso(a.iso)
        print(msg)
        sys.exit(0 if ok else 1)
    if a.mods_only:
        if not a.out:
            sys.exit('--mods-only needs --out')
        print('Written:', write_ini(a.out, a.iso, a.mod))
        return
    if not a.iso or not a.out:
        sys.exit('A build needs --iso and --out (or run without arguments for the window)')
    ok, msg = build(a.iso, a.out, a.mod, a.engine, a.accept_microsoft_license, a.dev, jobs=a.jobs)
    print(msg)
    sys.exit(0 if ok else 1)


if __name__ == '__main__':
    main()
