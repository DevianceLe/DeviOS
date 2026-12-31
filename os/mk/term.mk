# mk/term.mk -- the Terminal, the shell with the commands, and Settings.  `make dvsh dv-term dv-settings` on the PC;
# build.dv's step `term` in the OS.
#
#  dvsh         the POSIX shell (user/term/sh_*.c) and the system's commands
#               (cmd_*.c, regex.c) in one program; user/term/pshim.c is proc.h's
#               process calls over Linux system calls.  /usr/bin/<command> (one
#               for each of TERM_CMDS) is a copy of user/term/cmd-stub (build/term/bin/),
#               "#!/usr/bin/dvsh -A": dvsh runs the command the file is named after.
#  dv-term      the Terminal window (user/term/term.c, term_vt.c) on the toolkit, and shells.c's shell choice.
#  dv-settings  user/settings/ (set.h says how it is put together) on the toolkit; system settings through
#               /proc/devctl (kernel/addons/linux/devctl.c).
DVSH_SRCS = $(addprefix user/term/,dvsh pshim cmdutil sh_parse sh_expand sh_exec sh_builtin sh_edit cmd_file cmd_text cmd_sys regex)
DVSH_KSRCS = kernel/klib kernel/clock kernel/crypto_sha256
DVSH_CFLAGS = -Ikernel -Iuser/include -Iuser/term
DVSH_KCFLAGS = -DUI_BACKEND_WAYLAND   # klib, clock, crypto_sha256: their ring-3 halves
DVSH_HDRS = $(wildcard kernel/*.h user/include/*.h user/term/*.h)
DVSH_OBJS = $(addprefix build/term/,$(addsuffix .o,$(notdir $(DVSH_SRCS) $(DVSH_KSRCS) $(DVSYS_SRCS))))
# the commands dvsh answers to by name (cmd_*.c's and sh_builtin.c's programs but sh, "["
# and file, whose /usr/bin/file is alpine-base's): one stub each in /usr/bin; `dvsh --list`
# prints them all from the program itself (dvsh runs file as its own when no file is in $PATH)
TERM_CMDS = echo printf test true false kill \
            ls cat cp mv rm mkdir rmdir touch ln basename dirname realpath readlink stat chmod du df \
            mount umount sync pwd find \
            head tail wc sort uniq cut paste tr grep sed tee xargs seq yes expr rev fold nl od \
            hexdump xxd base64 sha256sum diff cmp comm more \
            ps sleep date uptime uname hostname whoami id env printenv clear reset dmesg free which man stty \
            edit open textview
$(call compile,term,$(DVSH_SRCS) $(DVSYS_SRCS),DVSH)
$(call compile,term,$(DVSH_KSRCS),DVSH,$(DVSH_KCFLAGS))
$(call program,dvsh,$(DVSH_OBJS))
$(call stubs,term,$(TERM_CMDS),user/term/cmd-stub)

TERM_SRCS = user/term/term user/term/term_vt user/term/shells
SETTINGS_SRCS = $(addprefix user/settings/,settings set_lib set_form devctl_client pg_look pg_display pg_displays pg_sound pg_net pg_power pg_input pg_time \
                pg_accounts pg_programs pg_updates pg_storage pg_devices pg_printers pg_recovery pg_dev pg_about pg_ext) \
                user/login/accounts user/login/simple user/login/login_auth user/login/login_ask user/login/login_pic apps/appkit/kit/app_png kernel/crypto_sha256
TERM_CFLAGS = -DUI_BACKEND_WAYLAND -Ikernel -Iuser/include
TERM_HDRS = $(wildcard kernel/*.h user/include/*.h user/login/*.h) user/term/term_vt.h user/settings/set.h
TERM_OBJS = $(addprefix build/term/win/,$(addsuffix .o,$(notdir $(TERM_SRCS))))
SETTINGS_OBJS = $(addprefix build/term/settings/,$(addsuffix .o,$(notdir $(SETTINGS_SRCS))))
$(call compile,term/win,$(TERM_SRCS),TERM)
$(call compile,term/settings,$(SETTINGS_SRCS),TERM)
$(call program,dv-term,$(TERM_OBJS) $(DVUI_OBJS))
$(call program,dv-settings,$(SETTINGS_OBJS) $(DVUI_OBJS))
dvsh: build/apps/dvsh
dv-term: build/apps/dv-term
dv-settings: build/apps/dv-settings
.PHONY: dvsh dv-term dv-settings
