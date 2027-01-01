# mk/sound.mk -- the sound programs (user/sound/*.c; protocols kernel/devsnd.h, kernel/uchr.h; package pkg-sound).
# dv-sound is the daemon the kernel starts with the desktop: the mixer, the event sounds, sound.conf, /dev/snd/dvsnd
# and the ALSA card for Linux programs (alsa.c); play and mixer are the commands, dv-mixer the mixer's window.  The
# kernel keeps the DMA ring (/dev/snd/dvhw, kernel/addons/sound/sound.c).  `make dv-sound` on the PC; build.dv's steps
# `sound` and `dvmixer` in the OS.
SOUND_LSRCS = user/sound/sndlib kernel/klib $(DVSYS_SRCS)
SOUND_DSRCS = $(addprefix user/sound/,dv_sound alsa ctl cap devs eq eqctl)
SOUND_ALL = $(SOUND_DSRCS) user/sound/play user/sound/mixer $(SOUND_LSRCS)
SOUND_CFLAGS = -Ikernel -Iuser/include -Iuser/sound
SOUND_HDRS = $(wildcard kernel/*.h user/include/*.h user/sound/*.h)
SOUND_COMMON = $(addprefix build/sound/,$(addsuffix .o,$(notdir $(SOUND_LSRCS))))
SOUND_DOBJS = $(addprefix build/sound/,$(addsuffix .o,$(notdir $(SOUND_DSRCS))))
$(call compile,sound,$(SOUND_ALL),SOUND)
$(call program,dv-sound,$(SOUND_DOBJS) $(SOUND_COMMON))
$(call program,play,build/sound/play.o $(SOUND_COMMON))
$(call program,mixer,build/sound/mixer.o $(SOUND_COMMON))
dv-sound: build/apps/dv-sound build/apps/play build/apps/mixer
.PHONY: dv-sound
# dv-mixer (user/dvmixer/: the mixer and the Equalizer window) is an app on the toolkit's objects (mk/lib.mk)
DVMIXER_SRCS = user/dvmixer/dvmixer user/dvmixer/eqwin
DVMIXER_OBJS = $(addprefix build/dvui/,$(addsuffix .o,$(notdir $(DVMIXER_SRCS))))
$(call compile,dvui,$(DVMIXER_SRCS),DVUI)
$(call program,dv-mixer,$(DVMIXER_OBJS) $(DVUI_OBJS))
