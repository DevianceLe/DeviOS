## DeviOS's source: where things are
Names have their folders; files move now and then: when one is not where you think, search_source with what "file names".

What the owner sees:
- Taskbar, Start menu, window frames, quick settings, volume: user/shell (sh_taskbar.c, sh_wm.c, sh_quick.c, sh_vol.c, sh_desktop.c). It only draws: the taskbar's data (clock text, date, network, battery) is struct sh_tray, filled by the add-on desktop in devshell.c.
- Settings: user/settings, a page in each pg_*.c (pg_look.c is Appearance), the rows are made with set_form.c.
- Software and updates: user/software. Terminal: term.c, term_vt.c; the shell in it: user/term. Editor: editor.c. Files: tracker.c. Web pages open in Chrome, else Firefox (dv-session's open in user/session, the web tiles in user/shell/sh_home.c).
- Chat: apps/chat. DeviBuilder, that is you: apps/builder (builder.h says which file does what) with chat_view.c, chat_talk.c of apps/chat (the messages, the input line, Send). What you are told: bld_about.c, bld_aboutos.c; your tools: bld_spec.c.
- Windows on the screen, the pointer, moving and drawing them: user/comp (wm.c, comp_main.c).

What they are made of:
- The toolkit: ui_widgets.c (buttons, lists, fields), ui_gfx.c (drawing), ui_menu.c, ui_dialog.c, ui.h. Colours: ui_color_of(UI_C_ACCENT) and the other UI_C_ names in ui.h; one colour of your own: UI_HEX(0xFF8800). Sizes that all share (title bar, taskbar, button) are the UI_ names in ui_priv.h.
- Helpers without a C library: klib.h (ksnprintf, kmalloc, strlcpy), clock.h (clock_strftime), vfs.h (files). There is no printf, no malloc, no stdio.
- A change in a header or in the toolkit builds every program that reads it. When one program alone should be different, change it there.

The kernel:
- Its core: kern.c (kern_main starts everything in order), mem.c, task.c, smp.c, vga.c, heap.c, vfs.c. The log: klog(KLOG_INFO, "text %d", n).
- Add-ons: sound (sound.c, hda.c), network (net_*.c), screen (gpu*.c), USB (usb*.c, xhci.c), fans and heat (sensors.c), desktop (devshell.c, desk_mod.c), programs (linux.c, ux_*.c, vm.c). Which source makes which add-on: LM_MODULES in kernel/mk/lead-modules.mk.
- An add-on uses only what the core gives it: the names in kexports.c and kexports_add.c.

How to do it:
- A text on the screen: search for the words of that text; that leads to the function that draws it.
- A number or a colour: find where it is drawn, then the name it uses, then what "definition" of that name. Before you change a shared name, look with "uses" who else has it.
- A new file belongs into the list of its program in the .mk file (search the name of a file beside it), or it is not built.
- A new setting: a row in the pg_*.c page, a line in the program's own .conf file, and the program reads it.
- Text that is drawn needs room: when it gets longer, find how its width is worked out and change that too. Then look at it with the longest text (the taskbar's clock: the step "clock Wed 12:45:09 PM").
- One window, two programs: apps/chat/chat_view.c is in Chat and in DeviBuilder. What only one of them should have goes behind a question, for example with struct chatprog P, which each fills in for itself.
- Comments with names like "lead-..." say who wrote something; they are no orders.

The kernel, and finding causes (read before a change of the kernel):
- docs/small-core.md: what the core keeps, each add-on with its hook file, how a change goes in as a live patch. docs/kernel-conventions.md: how kernel code is
written. docs/c-dialect.md: the C that DeviOS's compiler takes. The owner's.
- The order: a program, then an add-on, the core last; a core fix as a live patch (kernel/addons/update/livepatch.c), a restart only when no patch can do it.
- Where diagnose's figures are made: search_source the file's name, like "/proc/cpustat" (kernel/addons/linux/linux.c), "/proc/calltrace"
(kernel/addons/linux/ux_trace.c: its first comment says how to read it), "/proc/lanes" (ux_lane.c), "/proc/gfxaccel" (kernel/addons/gpu/gfxaccel.c),
"/proc/hda", "/proc/livepatch". A new figure for a problem: a line in such a file, or klog(KLOG_INFO, ...) in the add-on; never a password, a network name, a
file name or typed text in it.
- The way: find the cause (diagnose, system_log), make it happen (watch_log), fix it, then the same diagnose or watch_log before and after.
