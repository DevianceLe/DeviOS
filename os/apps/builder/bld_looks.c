/* bld_looks.c -- how DeviBuilder's window looks and what it says (builder.h): the colours of its buttons, its words, the ideas in the empty window.  A
 * wish like "the Send button orange" or "another greeting" is one line here.  Where the buttons stand: Send, Stop, New chat in view_draw()
 * of apps/chat/chat_view.c; those over the input in bld_view.c; those at the left and over the talk in bld_side.c and bld_chview.c.  Its size: LOOKS_W, LOOKS_H,
 * SIDE_W in builder.h. */
#include "builder.h"

/* A button's own colour, like UI_HEX(0xFF8800) for orange.  0: the desktop's, which the owner chooses in Settings. */
uint32_t looks_colour(int id)
{
    switch (id) {
    case B_SEND:     return 0;                               /* "Send" */
    case B_STOP:     return 0;                               /* "Stop" */
    case B_NEW:      return 0;                               /* "New chat" */
    case B_NEWAPP:   return 0;                               /* "New app" */
    case B_START:    return 0;                               /* "Open": starts the open app */
    case B_STOPAPP:  return 0;                               /* "Close it" */
    case B_GOON:     return 0;                               /* "Go on" */
    case B_AGAIN:    return 0;                               /* "Try again" */
    case B_MEND:     return 0;                               /* "Let it be mended" */
    case B_OFFER:    return 0;                               /* "Put it in" */
    case B_IDEA:     return 0;                               /* the ideas in the empty window */
    }
    return 0;
}

/* The words of the window: over the talk, in the empty input, in the empty window. */
const char *looks_words(int which)
{
    const struct proj *p = proj_cur();
    int os = proj_os();
    if (win_chat) return which == WD_HEAD ? "Help chat" : which == WD_HINT ? "Write your message here" : which == WD_HELLO ? "Hello! How can I help?" : 0;
    if (which == WD_HEAD) return os ? "DeviOS itself" : p ? p->name : "The language model on your PC";
    if (which == WD_HINT) return os ? "What should be different in DeviOS?" : p ? "What should change?" : "Write a message";
    if (which == WD_HELLO) return os ? "What should be different in DeviOS?" : !p ? "Hello! What shall we build?" : p->folder ? "What shall we do in this folder?" : p->build ? "What should change?" : "What should it do?";
    if (which == WD_HELLO2 && os && FULL) return "Say what you want: a taller taskbar, a clock with seconds, another color for DeviBuilder's buttons. DeviBuilder changes DeviOS's own source, builds it and tries it. "
        "Full mode is on: it goes in without a question, and comes back by itself when it breaks.";
    if (which == WD_HELLO2) return os ? "Say what you want: a taller taskbar, a clock with seconds, another color for DeviBuilder's buttons. DeviBuilder changes DeviOS's own source, builds it and tries it. "
        "Nothing goes in before you click Yes, and it goes back by itself unless you keep it." :
        p && p->folder ? (bld_private_shut() ? "This session works in your folder: DeviBuilder reads its files, changes them, builds and runs what is in it, and asks you before a command runs. "
        "Private files (keys, passwords) stay shut. Nothing of your other sessions is in this one." : "This session works in your folder: DeviBuilder reads its files, changes them, builds and runs what is in it, and asks you before a command runs. "
        "Private files too. Nothing of your other sessions is in this one.") :
        p ? "Say what the app should do and look like. DeviBuilder writes it, builds it on this computer, tries it and starts it." :
        "Say what app you want, what should be different in DeviOS, or ask about this computer. The answers come from the language model on your own PC. Nothing leaves your home network.";
    return p ? "Enter sends, Shift+Enter starts a new line." : "Or begin with one of these:";
}

/* What the empty window offers: the words on the button, and what is sent with a click. */
const struct idea idea[] = {
    { "A kitchen timer with a sound", "Make a kitchen timer with a sound." },
    { "A notes app", "Make a notes app: a list of notes that I can add, change and delete." },
    { "A snake game", "Make a snake game." },
    { "Free some disk space", "Free some disk space." },
    { "What is slowing my computer down?", "What is slowing my computer down?" },
    { 0, 0 }
};
