/* bld_spec.c -- the list of the model's tools (builder.h): what the request to the model has as "tools".  Three lists: in the project DeviOS the
 * model gets `lookups`, `devios` and the actions for the running machine (ship_acts: try_program, run_test, reload_addon ...), in a
 * folder the owner opened `lookups`, `folders` and the administrative actions, everywhere else `lookups`, `apps` and the administrative actions
 * (apps/actions; the keeper has that list).  In Full mode all have all the actions.
 *
 * A NEW TOOL is one more entry here, FN1(name, what it does, its arguments, those it cannot do without), and one line in the table of
 * bld_tools.c.  Write the words for a small model: what it gets, not how it is made. */
#include "builder.h"

/* ------------------------------------------------------------ everywhere: they only read (bld_lookup.c) */
static const char lookups[] =
    "{\"type\":\"function\",\"function\":{\"name\":\"system_log\",\"description\":\"The newest lines of this computer's system log.\","
      "\"parameters\":{\"type\":\"object\",\"properties\":{\"lines\":{\"type\":\"integer\",\"description\":\"how many, 1 to 400; 80 if left out\"},"
      "\"word\":{\"type\":\"string\",\"description\":\"only lines with this word\"},"
      "\"problems_only\":{\"type\":\"boolean\",\"description\":\"only warnings and errors\"}}}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"system_numbers\",\"description\":\"Time, uptime, version, CPU use, memory, heat, fans, power plan, network state.\","
      "\"parameters\":{\"type\":\"object\",\"properties\":{}}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"running_programs\",\"description\":\"The running programs with their CPU use and memory.\","
      "\"parameters\":{\"type\":\"object\",\"properties\":{}}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"disk_use\",\"description\":\"Size and free space of the disks.\","
      "\"parameters\":{\"type\":\"object\",\"properties\":{}}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"installed_packages\",\"description\":\"Installed packages with versions, and the last updates.\","
      "\"parameters\":{\"type\":\"object\",\"properties\":{\"word\":{\"type\":\"string\",\"description\":\"only packages with this word\"}}}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"find_program\",\"description\":\"Programs that can be installed, by a word in their name or description.\","
      "\"parameters\":{\"type\":\"object\",\"properties\":{\"word\":{\"type\":\"string\",\"description\":\"like doom\"}},\"required\":[\"word\"]}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"largest_files\",\"description\":\"What takes the most space: the largest folders and files with their sizes.\","
      "\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"only in this folder; left out: the whole disk\"}}}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"list_folder\",\"description\":\"What is in a folder. The owner's files are in /home/user.\","
      "\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"the full path, or a folder in the open project like user/shell\"}},\"required\":[\"path\"]}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"diagnose\",\"description\":\"DeviOS's own figures, to find the cause of a problem (slow, stutter, no sound, a crash, an add-on): "
      "cpustat (CPU time, the main loop's gaps and who kept it awake), livepatch (the core and its patches), modules (add-ons), modset, recovery, bootslot, coreswap, "
      "lanes and dvlinux (the Linux layer), gfxaccel (GPU drawing), hda (sound card), irqs, cpupstate, powerplan, sensors, meminfo, memstat (memory per process), "
      "netwhy (network), log (newest 200 log lines), status and stat (one process), calltrace (one process's system calls for 1.5 s: where its time goes). Only reads.\","
      "\"parameters\":{\"type\":\"object\",\"properties\":{\"what\":{\"type\":\"string\",\"enum\":[\"cpustat\",\"livepatch\",\"modules\",\"modset\",\"recovery\",\"bootslot\",\"coreswap\","
      "\"lanes\",\"dvlinux\",\"gfxaccel\",\"hda\",\"irqs\",\"cpupstate\",\"powerplan\",\"sensors\",\"meminfo\",\"memstat\",\"netwhy\",\"log\",\"status\",\"stat\",\"calltrace\"]},"
      "\"pid\":{\"type\":\"integer\",\"description\":\"status, stat, calltrace: the process (running_programs names them)\"}},\"required\":[\"what\"]}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"watch_log\",\"description\":\"Waits until a word shows up in NEW lines of the system log, up to some minutes, and gives the matching lines "
      "with a few around them. To catch a problem: start it, then make the problem happen (or ask the owner to). The word may be a small pattern: . * + ? ^ $ [a-z] \\\\d a|b.\","
      "\"parameters\":{\"type\":\"object\",\"properties\":{\"word\":{\"type\":\"string\",\"description\":\"like crash or gpu: .*fail\"},"
      "\"minutes\":{\"type\":\"integer\",\"description\":\"1 to 30; 5 if left out\"}},\"required\":[\"word\"]}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"read_text_file\",\"description\":\"The text of a file, its first 64 KB.\","
      "\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"the full path, or a file in the open project like mk/apps.mk\"}},\"required\":[\"path\"]}}}";

#define FN(n, d, props) "{\"type\":\"function\",\"function\":{\"name\":\"" n "\",\"description\":\"" d "\",\"parameters\":{\"type\":\"object\",\"properties\":{" props "}}}"
#define STR(n, d) "\"" n "\":{\"type\":\"string\",\"description\":\"" d "\"}"
#define FN1(n, d, props, req) "{\"type\":\"function\",\"function\":{\"name\":\"" n "\",\"description\":\"" d "\",\"parameters\":{\"type\":\"object\",\"properties\":{" props "},\"required\":[" req "]}}}"
#define INT(n, d) "\"" n "\":{\"type\":\"integer\",\"description\":\"" d "\"}"
#define TODO_FN FN1("todo_write", "Keeps the to-do list the owner sees at the side. Give the whole list each time. For work of three steps or more: write it first, " \
        "mark one in_progress, and completed as soon as it is done.", "\"todos\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{" \
        STR("content", "one step, like Draw the minutes bigger") ",\"status\":{\"type\":\"string\",\"enum\":[\"pending\",\"in_progress\",\"completed\"]}},\"required\":[\"content\",\"status\"]}}", "\"todos\"")
#define READ_FN(like) FN1("read_source", "Reads a file of the open project. Of a long one it gives the functions with their lines first: then read a part of it.", \
        STR("file", like) "," INT("from", "the first line, for a part of it") "," INT("lines", "how many lines of it, 200 if left out"), "\"file\"")

/* ------------------------------------------------------------ making apps */
#define FOLDER_FN FN1("open_folder", "Opens a folder of the owner's own as this session's project, to work on what is in it, when the owner named it and wants that. The owner is asked first.", \
        STR("path", "the folder, like ~/Documents/myproject"), "\"path\"")
#define DEVIOS_FN FN("change_devios", "For a wish that is about DeviOS itself (the desktop, the taskbar, Settings, a program that came with it, the kernel, DeviBuilder): " \
        "this session goes into the project DeviOS, with this talk, to change its source.", "") "}"
static const char apps[] =
    DEVIOS_FN ","
    FOLDER_FN ","
    FN1("new_project", "Makes a new app's project and opens it. The owner is asked first.", STR("name", "the app's name, like Egg Timer") ","
        "\"kind\":{\"type\":\"string\",\"enum\":[\"window\",\"python\"],\"description\":\"window: C with a window (the usual one); python: no window\"}", "\"name\"") ","
    FN1("write_source", "Writes a whole file of the open project, new or over the old one.", STR("file", "like main.c") "," STR("content", "the whole text"), "\"file\",\"content\"") ","
    FN1("edit_source", "Changes one place in a file of the open project.", STR("file", "like main.c") "," STR("old", "the text that stands there now, exactly, and only once in the file") ","
        STR("new", "what takes its place"), "\"file\",\"old\",\"new\"") ","
    READ_FN("like main.c") ","
    FN1("search_source", "Finds a word in the files of the open project, with the lines it stands in.", STR("word", "a word of the source, like on_event"), "\"word\"") ","
    FN("build", "Compiles the open project. Gives the errors, or that it worked.", "") "},"
    FN("look_at_app", "Starts the newest build unseen, with nothing saved yet, does the steps in it, and gives what stands in its window before and after them, what each step changed, "
       "its sounds and messages, and warnings about what is cut off or wrong. Then it is ended. Waiting is free: wait 60000 lets a minute pass at once.",
       "\"steps\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"what to try, in order, at most 24: click LABEL | click X Y | doubleclick LABEL | drag X Y X2 Y2 | "
       "type TEXT (into the field that has the keyboard: click it first) | key NAME (enter, left, space, ctrl+s) | wait MILLISECONDS or wait 1 day | shot (looks in between) | restart (closes it and starts it again with what it saved) | file NAME TEXT (puts a file with that text into its folder) | icon (shows its icon, from icon.txt)\"}") "},"
    FN("start_app", "Starts the open project's app for the owner and tells how it began, or how it crashed.", "") "},"
    FN("stop_app", "Ends the open project's app.", "") "},"
    FN("app_output", "What the app has printed, and how it ended.", "") "},"
    FN("go_back", "Puts the sources and the program of an earlier build back.", "\"build\":{\"type\":\"integer\",\"description\":\"which; left out: the one before\"}") "},"
    FN1("kit_lookup", "Finds functions, types and constants of app.h by a word in their name, or gives a whole example app by its name.", STR("word", "like list or UI_C; an example: weather, calculator, notes, paint, snake, counter"), "\"word\"") ","
    FN("add_to_start", "Puts the open project's app into the Start menu. The owner is asked first.", "") "},"
    FN("ask_internet", "Asks the owner to let the open project's app use the internet. For an app that needs data from there: right after new_project.", "") "},"
    FN1("ask_outside_fence", "Asks the owner to let the open project's app run outside the fence, as an ordinary program with all the owner's rights. Only for an app that needs the system itself: devices, system files, other programs, the kernel's calls.",
        STR("why", "what the app needs that the fence does not allow, in one or two plain sentences"), "\"why\"") ","
    FN("remove_from_start", "Takes an app that was made here out of the Start menu. The owner is asked first.", STR("name", "the project's name; left out: the open one")) "},"
    TODO_FN;

/* ------------------------------------------------------------ in a folder the owner opened (bld_files.c; the keeper's kp_folders.c) */
static const char folders[] =
    FN1("search_source", "Finds a word in the files of the folder and the folders in it: the files and lines it stands in.", STR("word", "a word, like main or TODO") ","
        "\"what\":{\"type\":\"string\",\"enum\":[\"text\",\"file names\",\"any case\"],\"description\":\"text: exactly so (the usual one); file names; any case: big or small letters alike\"},"
        STR("folder", "only below this folder of it, like src; left out: everywhere") "," INT("lines", "how many at most, 1 to 200; 40 if left out"), "\"word\"") ","
    READ_FN("from the folder on, like src/main.c or README.md") ","
    FN1("edit_source", "Changes one place in a file of the folder.", STR("file", "from the folder on, like src/main.c") "," STR("old", "the text that stands there now, exactly, and only once in the file") ","
        STR("new", "what takes its place"), "\"file\",\"old\",\"new\"") ","
    FN1("write_source", "Writes a whole file of the folder, new or over the old one. Folders on the way are made.", STR("file", "from the folder on, like src/util.c") "," STR("content", "the whole text"), "\"file\",\"content\"") ","
    DEVIOS_FN ","
    FOLDER_FN ","
    FN1("new_project", "Makes a new app's project, for an app of DeviOS made with its kit, and opens it. The owner is asked first.", STR("name", "the app's name, like Egg Timer") ","
        "\"kind\":{\"type\":\"string\",\"enum\":[\"window\",\"python\"],\"description\":\"window: C with a window (the usual one); python: no window\"}", "\"name\"") ","
    TODO_FN;

/* ------------------------------------------------------------ in the project DeviOS (bld_files.c, bld_osbuild.c, bld_changes.c) */
static const char devios[] =
    FN1("name_change", "Opens a change of DeviOS: what is written afterwards belongs to it. Comes before the first write.", STR("name", "a few words the owner understands, like Taller taskbar") ","
        INT("change", "the number of an earlier change, to go on with it; left out: a new one"), "\"name\"") ","
    FN1("search_source", "Finds the place in DeviOS's source: the files and lines a word stands in.", STR("word", "one word, like taskbar or UI_TB_H") ","
        "\"what\":{\"type\":\"string\",\"enum\":[\"text\",\"file names\",\"definition\",\"uses\"],\"description\":\"text: anywhere (the usual one); file names; definition: where it is made; uses: who uses it\"},"
        STR("folder", "only below this folder, like user/shell; left out: everywhere") "," INT("lines", "how many at most, 1 to 200; 40 if left out"), "\"word\"") ","
    READ_FN("with its folder, like user/shell/sh_taskbar.c") ","
    FN1("edit_source", "Changes one place in a file.", STR("file", "with its folder") "," STR("old", "the text that stands there now, exactly, and only once in the file") ","
        STR("new", "what takes its place"), "\"file\",\"old\",\"new\"") ","
    FN1("write_source", "Writes a whole new file. For a file that is there take edit_source.", STR("file", "with its folder") "," STR("content", "the whole text"), "\"file\",\"content\"") ","
    FN("build", "Builds the parts of DeviOS that hang on what was changed. Takes a while. Nothing of it runs yet.", "") "},"
    FN1("look_at_program", "Starts a program of the newest build unseen, does the steps in it, and gives what stands in its window before and after them. Then it is ended.",
        STR("program", "a program that build named, like /usr/bin/dv-settings; the taskbar, the Start menu and the desktop are /usr/bin/dv-shell") ","
        "\"steps\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"what to try, in order, at most 24: click LABEL | click X Y | type TEXT | key NAME | wait MILLISECONDS | shot; in dv-shell also click start | clock TEXT (puts another text into the taskbar's clock)\"}", "\"program\"") ","
    FN1("offer_change", "Offers the newest build to the owner, who clicks Yes or No. After a yes it runs, and they are asked whether to keep it.",
        STR("what", "one or two plain sentences: what is different then, and what could go wrong"), "\"what\"") ","
    FN("what_changed", "Shows line by line what a change has changed in the source so far.", INT("change", "its number, 0: all of them; left out: the open one")) "},"
    FN1("take_back", "Takes a change out of DeviOS again. The owner is asked first.", INT("change", "its number"), "\"change\"") ","
    FN1("bring_over", "After an update of DeviOS: brings a change over to the new source.", INT("change", "its number; 0: all that are behind"), "\"change\"") ","
    TODO_FN;

/* ------------------------------------------------------------ the administrative actions: known to the keeper only, asked for once */
static struct sb acts;                                       /* entries like those above, with commas between them */
static struct sb list[3];                                    /* made from the pieces; 1: for the project DeviOS, 2: in a folder the owner opened */

static int asked;

static void acts_came(struct answer *a)
{
    asked = 0;
    if (a->n != FULL) { spec_load(); return; }               /* it was turned on or off meanwhile */
    sb_free(&acts);
    if (!a->rc) sb_put(&acts, TEXT(a, 0), a->text[0].n);
    sb_free(&list[0]);
    sb_free(&list[1]);                                       /* the project DeviOS has some of them too (ship_acts) */
    sb_free(&list[2]);
}
void spec_load(void)
{
    struct answer *a = acts.n || asked ? 0 : ask_keeper(W_ACTS, 0, acts_came);
    if (!a) return;
    a->n = FULL;
    asked = 1;
}
void spec_again(void) { sb_free(&acts); sb_free(&list[0]); sb_free(&list[1]); sb_free(&list[2]); spec_load(); }

/* the pieces above, without what they say about asking when nobody is asked */
static void piece(struct sb *s, const char *t)
{
    static const char *const not[] = { " The owner is asked first.", ", who clicks Yes or No. After a yes it runs, and they are asked whether to keep it.", 0 };
    while (*t) {
        const char *at = 0;
        int k = -1;
        for (int i = 0; FULL && not[i]; i++) { const char *p = strstr(t, not[i]); if (p && (!at || p < at)) { at = p; k = i; } }
        if (!at) { sb_put(s, t, -1); return; }
        sb_put(s, t, (int)(at - t));
        if (k == 1) sb_put(s, ": in Full mode it goes in at once, and stays by itself when everything runs.", -1);
        t = at + strlen(not[k]);
    }
}

const char *spec_acts(void) { return acts.n ? acts.p : ""; }

/* In the project DeviOS the work on the running machine: a test program behind the fence before and after a change (no card), a test of the
 * source, an add-on loaded again, a service or boot job restarted, a check switched, a program that hangs ended; the other actions only in Full mode */
static const char *const ship[] = { "try_program", "run_test", "reload_addon", "restart_service", "switch_check", "end_program", 0 };
static int ship_act(const char *name) { for (int i = 0; ship[i]; i++) if (!strcmp(ship[i], name)) return 1; return 0; }
static void ship_acts(struct sb *s)                          /* ",entry" for each of them that the keeper's list has */
{
    struct sb all = { 0 }, n = { 0 };
    sb_put(&all, "[", 1);
    sb_put(&all, acts.p, acts.n);
    sb_put(&all, "]", 1);
    const char *e = all.p + all.n, *t;
    for (int i = 0; (t = js_at(all.p, e, i)); i++) {
        n.n = 0;
        js_str(js_get(js_get(t, e, "function"), e, "name"), e, &n);
        if (!n.n || !ship_act(n.p)) continue;
        sb_put(s, ",", 1);
        sb_put(s, t, (int)(js_skip(t, e) - t));
    }
    sb_free(&all);
    sb_free(&n);
}

int act_known(const char *name)
{
    char k[80];
    ksnprintf(k, sizeof k, "\"name\":\"%.60s\"", name);
    return acts.n && (!proj_os() || FULL || ship_act(name)) && strstr(acts.p, k) != 0;
}

static const char *without(const struct sb *all)        /* the list, but for those that are barred just now */
{
    static struct sb s;
    struct sb n = { 0 };
    const char *e = all->p + all->n, *t;
    s.n = 0;
    for (int i = 0; (t = js_at(all->p, e, i)); i++) {
        n.n = 0;
        js_str(js_get(js_get(t, e, "function"), e, "name"), e, &n);
        if (n.n && call_barred(n.p)) continue;
        sb_put(&s, s.n ? "," : "[", 1);
        sb_put(&s, t, (int)(js_skip(t, e) - t));
    }
    sb_put(&s, "]", 1);
    sb_free(&n);
    return s.p;
}

const char *tools_spec(void)
{
    if (win_chat) return chat_tools();
    int os = proj_os(), fold = !os && proj_folder();
    struct sb *s = &list[fold ? 2 : os];
    if (s->n) return calls_barred() ? without(s) : s->p;
    sb_fmt(s, "[");
    sb_put(s, lookups, -1);
    sb_put(s, ",", 1);
    piece(s, os ? devios : fold ? folders : apps);
    if ((!os || FULL) && acts.n) { sb_put(s, ",", 1); sb_put(s, acts.p, acts.n); }
    else if (acts.n) ship_acts(s);
    sb_put(s, "]", 1);
    return s->p;
}
