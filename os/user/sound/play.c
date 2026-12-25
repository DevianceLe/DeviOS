/* play.c -- the `play` command, a ring-3 program
 * since stage 7 (it was kernel/addons/sound/sound.c's).  It decodes the WAV itself and
 * plays it in its own /dev/snd/dvsnd stream; Ctrl-C ends the process and
 * the kernel stops the stream at once.
 *
 *   play FILE.wav [-v 0-100] [-l] */
#include "snd.h"
#include "sound.h"
#include "klib.h"
#include "vfs.h"
#include "dvsys.h"

static int usage(void)
{
    snd_printf(2, "usage: play FILE.wav [-v 0-100] [-l]\n");
    return 2;
}

int main(int argc, char **argv)
{
    int pct = 100, loop = 0;
    const char *file = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-l"))
            loop = 1;
        else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            snd_printf(1, "usage: play FILE.wav [-v 0-100] [-l]\n"
                          "Play a RIFF/WAVE PCM file (8/16-bit, mono/stereo, any rate) and wait until it ends.\n"
                          "  -v N  volume 0-100 (on top of the mixer volume)\n  -l    loop until Ctrl-C\n");
            return 0;
        } else if (a[0] == '-' && a[1] == 'v' && (a[2] || i + 1 < argc)) {
            char *e;
            pct = (int)kstrtol(a[2] ? a + 2 : argv[++i], &e, 10);
            if (*e || pct < 0 || pct > 100)
                return usage();
        } else if (a[0] == '-' && a[1])
            return usage();
        else
            file = a;
    }
    if (!file)
        return usage();
    void *data;
    size_t len;
    struct snd_wav w;
    int16_t *pcm = 0;
    int rc = vfs_read_all(file, &data, &len, 64u << 20);
    if (rc >= 0) {
        rc = snd_wav_parse(data, len, &w);
        if (!rc && !(pcm = snd_wav_pcm16(&w)))
            rc = -ENOMEM;
        kmfree(data);
    }
    int fd = rc < 0 ? rc : snd_open();
    struct snd_info in;
    if (rc >= 0 && (fd < 0 || snd_info(fd, &in) < 0 || !in.ready))
        rc = -ENODEV;
    static struct snd_out o;
    if (rc >= 0)
        rc = snd_out_init(&o, fd, 0);
    if (rc >= 0)
        rc = snd_out_add(&o, pcm, pcm, w.frames, w.rate, w.channels, (int)(snd_cubic_q16(pct) >> 8), loop);
    if (rc < 0) {
        snd_printf(2, "play: %s: %s\n", file, rc == -ENODEV ? "no sound device" : kstrerror(rc));
        return 1;
    }
    for (;;) {
        int t = snd_out_pump(&o);
        if (t < 0)
            break;
        dv_sleep_ms((uint32_t)t);
    }
    return 0;
}
