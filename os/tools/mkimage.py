#!/usr/bin/env python3
"""mkimage.py OUT.img [--install | --ask] -- a disk image of DeviOS from what `make` built.

OUT.img is a raw disk: the boot sector, stage 2, the kernel, and from LBA 4000000 on the files (tools/mkmanifest.py).
It is sparse: a few GB long, but only what is in it takes room.  Everything in data/, every program in build/, the
kernel's add-ons and the compiler go in.  DeviOS runs from it with changes kept in memory: a restart forgets them.

--install makes a medium that INSTALLS: started from it, DeviOS erases the computer's first SATA drive without asking
and puts itself there.  Only for a computer (or a virtual machine) whose drive may be erased.

--ask makes a medium that asks on the screen before it writes anything: which drive, and whether DeviOS goes beside the
system there or takes all of it, which then wants the word ERASE (docs/shared-drive.md, docs/nvme-root.md).
"""
import hashlib, os, shutil, subprocess, sys
os.chdir(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
args = [a for a in sys.argv[1:] if a not in ('--install', '--ask')]; install = '--install' in sys.argv; ask = '--ask' in sys.argv
if len(args) != 1 or (install and ask) or args[0].startswith('-'): sys.exit(__doc__)
out = args[0]
if os.path.exists(out) and not os.path.isfile(out): sys.exit(f'{out} is not a file: this script only makes image files')
for f in ('boot.bin', 'anim.bin', 'anim-disk.bin', 'kernel/kernel.bin', 'kernel/mod/outputs.txt', 'build/apps/dv-shell', 'boot/efi/devios.efi'):
    if not os.path.exists(f): sys.exit(f'{f} is missing: run make first')
files = {}
for d, _, fs in os.walk('build/apps'):                             # the programs
    for f in fs: files['/usr/bin/' + f] = os.path.join(d, f)
files['/usr/bin/devios-bootcheck'] = files.pop('/usr/bin/bootcheck')
files['/usr/lib/devibuilder/dv-builder'] = files.pop('/usr/bin/dv-builder'); files['/usr/bin/dv-builder'] = files.pop('/usr/bin/dv-keeper')
files.pop('/usr/bin/dv-discord', None)                             # the starter of a program that is not here (pkg/app-discord.pkg)
files['/usr/lib/devios/drive-to-ext4'] = files.pop('/usr/bin/drive-to-ext4')
for n in ('term', 'session', 'net', 'sys'):                        # the commands: small files that name the program which has them
    for f in os.listdir(f'build/{n}/bin'): files.setdefault('/usr/bin/' + f, f'build/{n}/bin/{f}')
for f, n in (('cc64', 'cc'), ('as', 'as'), ('ld', 'ld'), ('ar', 'ar')):      # the compiler, when `make tools` built it
    if os.path.exists(f'compiler/{f}.bin'): files['/usr/bin/' + n] = f'compiler/{f}.bin'
for f in os.listdir('compiler/include'):
    if f.endswith('.h'): files['/usr/lib/cc/include/' + f] = 'compiler/include/' + f
files['/hello.c'] = 'compiler/hello.c'
if os.path.exists('build/appkit/libapp.a'):                        # the kit that builds apps (make appkit)
    var = lambda v: subprocess.run(['make', '-s', 'print-' + v], stdout=subprocess.PIPE, text=True, check=True).stdout.split()
    k = '/usr/lib/appkit/'; files[k + 'libapp.a'] = 'build/appkit/libapp.a'
    for f in var('APPKIT_INCLUDE'): files[k + 'include/' + os.path.basename(f)] = f
    for f in ('guide.md', 'devios.md'): files[k + f] = 'apps/appkit/' + f
    for e in var('APPKIT_EXAMPLES'):
        for f in ('main.c', 'app.conf'): files[f'{k}examples/{e}/{f}'] = f'apps/appkit/examples/{e}/{f}'
for l in open('kernel/mod/outputs.txt'):                           # the add-ons
    if l.strip(): src, dst = l.split(); files[dst] = src
for f in list(files):
    if os.path.exists('data' + f): del files[f]                    # data/ has a file of its own for it
work = 'build/image/' + os.path.basename(out) + '/'                 # each image has its own: several can be made at once
shutil.rmtree(work, ignore_errors=True); shutil.copytree('data', work + 'data', symlinks=True)
apps = work + 'data/usr/share/applications/'
for f in os.listdir(apps):                                         # no entry in the Start menu for a program that is not here (Firefox, Discord ...)
    prog = next((l[5:].split()[0] for l in open(apps + f) if l.startswith('Exec=')), '')
    if prog.startswith('/') and prog not in files and not os.path.exists('data' + prog): os.unlink(apps + f)
    if prog == '/usr/bin/prism': os.unlink(apps + f)
kernel = open('kernel/kernel.bin', 'rb').read(); ident = hashlib.sha256(kernel).hexdigest()[:10]
def text(name, s): open(work + name, 'w').write(s); return work + name
files['/etc/devios-release'] = text('devios-release', f'build={ident}\n')
files.update({'/boot/mbr.bin': 'boot.bin', '/boot/stage2-disk.bin': 'anim-disk.bin', '/boot/kernel.bin': 'kernel/kernel.bin', '/boot/devios.efi': 'boot/efi/devios.efi'})
if install or ask: files['/etc/devios/autoinstall'] = text('autoinstall', f'build={ident}\ntarget=disk\n' + ('choose=1\n' if ask else ''))
if os.path.exists(out): os.unlink(out)
with open(out, 'wb') as f:
    f.truncate(3 << 30)
    f.write(open('boot.bin', 'rb').read(512)); f.seek(512); f.write(open('anim.bin', 'rb').read()); f.seek(17 * 512); f.write(kernel)
r = subprocess.run([sys.executable, 'tools/mkmanifest.py', out, work + 'data'] + [f'{d}={s}' for d, s in sorted(files.items())], stdout=subprocess.PIPE, text=True)
if r.returncode: os.unlink(out); sys.exit(r.returncode)
print(f'{out}: build {ident}, {len(files)} files and data/' + (' -- INSTALLS: it erases the first SATA drive of the computer it starts on' if install else ' -- asks which drive DeviOS goes on' if ask else ''))
