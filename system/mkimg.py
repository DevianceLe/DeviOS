#!/usr/bin/env python3
"""mkimg.py OUTDIR [ADDDIR] -- the browser edition's disk: kernel.bin and rdisk.bin
(the manifest and the files, as stage 2 leaves them in RAM: LBA 4000000 on).
Run it after `make` in this tree.  Only what the desktop, the apps below and
the network need; ADDDIR's files (Doom) are added on top."""
import os, sys, shutil, subprocess
os.chdir(os.path.dirname(os.path.abspath(__file__)))
out = sys.argv[1]; os.makedirs(out, exist_ok=True); st = out + '/root'; shutil.rmtree(st, ignore_errors=True)
def put(dst, src=None, text=None, mode=0o644):
    p = st + dst; os.makedirs(os.path.dirname(p), exist_ok=True)
    if text is not None: open(p, 'w').write(text)
    else: shutil.copyfile(src, p)
    os.chmod(p, mode)
# the add-ons: Linux programs, the network with the page's network card, the desktop, switching off
MODS = 'linux net e1000 desktop acpi'.split()
kabi = [l.split() for l in open('kernel/mod/outputs.txt') if l.strip()]
for repo, disk in kabi:
    if os.path.basename(repo)[:-3] in MODS:
        put(disk, repo); subprocess.run(['objcopy', '-g', '--remove-section=.comment', st + disk])
APPS = 'dv-compositor dv-session dv-shell dv-term dvsh dv-files dv-editor dv-about dv-browser dv-netd'.split()
for a in APPS: put('/usr/bin/' + a, 'build/apps/' + a, mode=0o755)
put('/usr/bin/devios-bootcheck', 'build/apps/bootcheck', mode=0o755)
put('/usr/bin/sh', 'build/apps/sh', mode=0o755)
# the system's commands that the manual has (dvsys: user/sys); not the ones for drives, graphics cards or updates
put('/usr/bin/dvsys', 'build/apps/dvsys', mode=0o755)
for c in 'irqstat lspci lsblk blkid blkfault modload modunload modreload modlist modinfo ksym poweroff swapon swapoff memstat memfg livepatch'.split():
    put('/usr/bin/' + c, 'user/sys/cmd-stub', mode=0o755)               # "#!/bin/sh": dvsh (there is no bash here)
# the small commands: each file only names the program that has them all
COMMANDS = {'term': 'base64 basename cat chmod clear cmp comm cp cut date df diff dirname dmesg du echo edit env expr false find fold free grep head hexdump hostname id kill ln ls man mkdir more mount mv nl od open paste printenv printf ps pwd readlink realpath reset rev rm rmdir sed seq sha256sum sleep sort stat stty sync tail tee test textview touch tr true umount uname uniq uptime wc which whoami xargs xxd yes',
            'session': 'app dv-open xdg-open', 'net': 'host ifconfig ip netstat nslookup ntpdate ping ss'}
for d in COMMANDS:
    for f in COMMANDS[d].split(): put('/usr/bin/' + f, f'user/{d}/cmd-stub', mode=0o755)
for f in 'about browser dvcomp dvshell editor files terminal'.split(): put(f'/usr/share/applications/{f}.desktop', f'data/usr/share/applications/{f}.desktop')
for f in 'group hostname profile motd'.split(): put('/etc/' + f, 'data/etc/' + f)
put('/etc/devios/clock.conf', text='ntpsync=0\n')        # Internet Time only by choice: `internet-time install`
put('/etc/passwd', text=open('data/etc/passwd').read().replace('/bin/bash', '/bin/dvsh'))        # bash is not on this disk
put('/etc/shells', text='/bin/sh\n/bin/dvsh\n')
put('/usr/bin/file', 'user/term/cmd-stub', mode=0o755)
put('/usr/share/fonts/devios-ui.dvf', 'data/usr/share/fonts/devios-ui.dvf'); put('/usr/share/icons/devios-ui.dvi', 'data/usr/share/icons/devios-ui.dvi')
put('/etc/ssl/certs/ca-certificates.crt', 'data/etc/ssl/certs/ca-certificates.crt')
for d, _, fs in os.walk('data/usr/share/www'):
    for f in fs: put('/' + os.path.relpath(os.path.join(d, f), 'data'), os.path.join(d, f))
i = open(st + '/usr/share/www/index.html').read(); c = '<div class="cards">\n'; assert c in i
i = i.replace('<li><span class="ok">Yes</span> <code>curl</code> and <code>wget</code> in the Terminal</li>\n', '')
put('/usr/share/www/index.html', text=i.replace(c, c + '<div class="card"><b>Inside this page</b><p><a href="http://devios.web/">devios.web</a>, a site served by the web page DeviOS runs in</p></div>\n', 1))
put('/usr/bin/dvnet', 'build/apps/dvnet', mode=0o755)
put('/usr/bin/internet-time', 'user/net/internet-time', mode=0o755)
num, _, pt = os.environ.get('WEB_BUILD', '296').partition('.')      # the build of the system it was made from: the boot intro says it
put('/etc/devios-release', text=f'build=web\nnumber={num}\n' + (f'point={pt}\n' if pt else ''))
put('/etc/devios/cmdline', text=os.environ.get('WEB_CMDLINE', 'loglevel=6') + '\n')
put('/README.txt', text='DeviOS, the browser edition.\n\nThis is the real system: the same kernel, desktop and apps as on a PC,\nrunning inside a web page. Nothing is saved when the page closes.\n\nIn Terminal, help lists the commands and man NAME explains one.\n')
for f in os.listdir(st + '/usr/bin'):               # the programs without their symbol tables: nothing here reads them
    q = st + '/usr/bin/' + f
    if open(q, 'rb').read(4) == b'\x7fELF': subprocess.run(['strip', q], check=True)
if len(sys.argv) > 2: shutil.copytree(sys.argv[2], st, dirs_exist_ok=True)
img = out + '/disk.img'
if os.path.exists(img): os.unlink(img)
with open(img, 'wb') as f: f.truncate(4400000 * 512)
r = subprocess.run([sys.executable, 'tools/mkmanifest.py', img, st], capture_output=True, text=True)
if r.returncode: sys.exit(r.stdout + r.stderr)
l = subprocess.run([sys.executable, 'tools/mkmanifest.py', '--list', img], capture_output=True, text=True).stdout.split('\n')
end = os.popen(f"du -B1 --apparent-size {img}").read()
with open(img, 'rb') as f:
    f.seek(4000000 * 512); b = f.read(64 << 20)
n = len(b.rstrip(b'\0')); n = (n + 4096) & ~4095
open(out + '/rdisk.bin', 'wb').write(b[:n]); shutil.copyfile('kernel/kernel.bin', out + '/kernel.bin'); os.unlink(img)
print(f"rdisk {n} bytes, kernel {os.path.getsize(out + '/kernel.bin')}, {len(l) - 1} entries")
