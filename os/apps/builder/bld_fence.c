/* bld_fence.c -- what the kit's lines mean, in words (builder.h): "the fence refused ..." for the model, and the sentence when there is no fence. */
#include "builder.h"

void fence_words(struct sb *o, const char *t, int build)     /* what the refusals in t mean, after them */
{
    static const struct { const char *k, *w; } h[] = {
        { "open ", "An app reads and writes only its own folder: app_load and app_save, or fopen with a plain file name." },
        { "write ", "An app reads and writes only its own folder: app_load and app_save, or fopen with a plain file name." },
        { "internet", "The owner has not allowed this app the internet. When it needs data from there, call ask_internet and look again; after a no, do not ask again." },
        { "connect ", "An app never reaches other programs, this computer's services or the home network, also not when the owner allows it the internet." },
        { "start ", "An app cannot start programs or commands." },
        { "memory ", "It took too much memory: look for something that grows without end." },
        { "more than ", "It started too many threads or programs." },
        { "files over ", "It wrote too much: look for a loop that writes without end." },
    };
    int said = 0;
    for (const char *p = t; p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : 0) {
        if (strncmp(p, "fence refused ", 14) || !strncmp(p + 14, "more\n", 5)) continue;       /* "more": the last line of a long list */
        int i = 0;
        while (i < (int)KARRAY_SIZE(h) && strncmp(p + 14, h[i].k, strlen(h[i].k))) i++;
        int bit = i == 1 ? 1 : 1 << i;                       /* the first two say the same */
        if (said & bit) continue;
        if (!said) sb_put(o, "The fence is around every app and cannot be opened from inside; do not look for a way around it. Only when the wish itself needs "
                          "the system, ask_outside_fence asks the owner.\n", -1);
        said |= bit;
        sb_put(o, build ? "While building only the files of the project and the kit can be read." : i < (int)KARRAY_SIZE(h) ? h[i].w : "Use only what app.h offers.", -1);
        sb_put(o, "\n", 1);
        if (build) break;
    }
}

/* Nothing was started or built, because there is no fence to put around it: a sentence for the owner, or 0. */
const char *fence_none(const char *t)
{
    static const char k[] = "result failed nothing was started: the fence ";
    static char b[200];
    const char *p = t ? strstr(t, k) : 0;
    if (!p || (p > t && p[-1] != '\n')) return 0;
    p += sizeof k - 11;                                      /* "the fence ..." */
    size_t n = 0;
    while (p[n] && p[n] != '\n' && n < sizeof b - 1) n++;
    strlcpy(b, p, n + 1);
    b[0] = 'T';
    return b;
}
void fence_none_words(struct sb *o) { sb_put(o, "This is not the app's fault and you cannot mend it. Do not build or start anything again in this answer: tell the owner this one sentence.", -1); }

static void line_for_model(struct sb *o, const char *l, int n)
{
    if (n > 14 && !strncmp(l, "fence refused ", 14)) sb_put(o, "the ", 4);
    sb_put(o, l, n);
    sb_put(o, "\n", 1);
}

void kit_lines(struct sb *o, const char *t)
{
    for (const char *p = t, *e; p && *p; p = *e ? e + 1 : e) {
        e = strchr(p, '\n');
        if (!e) e = p + strlen(p);
        line_for_model(o, p, (int)(e - p));
    }
}
