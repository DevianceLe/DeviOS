/* sw_names.c -- what people call the programs of Alpine's catalog, and one plain line on each.
 *
 * The catalog has only package names and its makers' own words ("Vector-based drawing program - svg compliant"), and
 * nothing that tells a program from the 20,000 libraries around it.  This is the part of it that people look for: they
 * lead the Programs page, in this order below their headings; everything else is found by typing.  Only programs that
 * can open a window here are in it as such: DeviOS speaks Wayland, so what draws through X11 alone is left out. */
#include "sw_progs.h"
#include "klib.h"

struct known { const char *pkg, *human, *line; };

static const struct known pics[] = {
    { "gimp", "GIMP", "Edits photos and pictures, in layers" },
    { "krita", "Krita", "Paints and draws, with brushes for artists" },
    { "inkscape", "Inkscape", "Draws logos, posters and plans that stay sharp at every size" },
    { "drawing", "Drawing", "A simple paint program" },
    { "mypaint", "MyPaint", "Paints on an endless canvas" },
    { "tuxpaint", "Tux Paint", "Painting for children" },
    { "kolourpaint", "KolourPaint", "A paint program like the one in old Windows" },
    { "drawpile-client", "Drawpile", "Several people draw on one picture over the internet" },
    { "darktable", "darktable", "Develops and sorts photos from a camera" },
    { "rawtherapee", "RawTherapee", "Develops raw photos from a camera" },
    { "digikam", "digiKam", "Sorts, finds and edits a large collection of photos" },
    { "shotwell", "Shotwell", "Sorts photos by date and event" },
    { "gthumb", "gThumb", "Looks through folders of pictures" },
    { "gwenview", "Gwenview", "Shows pictures, and turns or crops them" },
    { "eog", "Eye of GNOME", "Shows pictures" },
    { "loupe", "Loupe", "Shows pictures" },
    { "geeqie", "Geeqie", "Compares and sorts many pictures quickly" },
    { "nomacs", "nomacs", "Shows pictures, also raw photos" },
    { "blender", "Blender", "3D models, animations and films" },
    { "freecad", "FreeCAD", "Designs parts and machines in 3D" },
    { "openscad", "OpenSCAD", "3D models that are written like a program" },
    { "solvespace", "SolveSpace", "Small and quick 3D design" },
    { "leocad", "LeoCAD", "Builds with virtual LEGO bricks" },
    { "simple-scan", "Document Scanner", "Scans paper to pictures and PDFs" },
};
static const struct known office[] = {
    { "libreoffice", "LibreOffice", "Writes letters, calculates tables, shows slides; opens Word and Excel files" },
    { "libreoffice-writer", "LibreOffice Writer", "Only the word processor of LibreOffice" },
    { "libreoffice-calc", "LibreOffice Calc", "Only the spreadsheet of LibreOffice" },
    { "abiword", "AbiWord", "A small word processor" },
    { "gnumeric", "Gnumeric", "A small, exact spreadsheet" },
    { "calligra", "Calligra", "Letters, tables and slides, by KDE" },
    { "scribus", "Scribus", "Lays out flyers, magazines and books" },
    { "okular", "Okular", "Reads PDFs and e-books, and writes notes in them" },
    { "evince", "Evince", "Reads PDFs" },
    { "papers", "Papers", "Reads PDFs" },
    { "atril", "Atril", "Reads PDFs" },
    { "foliate", "Foliate", "Reads e-books" },
    { "xournalpp", "Xournal++", "Writes by hand, also on top of a PDF" },
    { "zotero", "Zotero", "Collects sources and cites them" },
    { "lyx", "LyX", "Writes papers and books with formulas" },
    { "ghostwriter", "ghostwriter", "Writes text with nothing in the way" },
    { "zim", "Zim", "A notebook whose pages link to each other" },
    { "gnote", "Gnote", "Short notes" },
    { "gnucash", "GnuCash", "Keeps the books, at home or in a small firm" },
    { "kmymoney", "KMyMoney", "Keeps an eye on your money" },
    { "gnome-calendar", "Calendar", "Appointments, by GNOME" },
    { "gnome-contacts", "Contacts", "An address book, by GNOME" },
};
static const struct known net[] = {
    { "chromium", "Chromium", "A web browser: Chrome without Google's own parts" },
    { "firefox-esr", "Firefox ESR", "Firefox that changes little: something new about once a year" },
    { "librewolf", "LibreWolf", "A web browser: Firefox with more privacy" },
    { "epiphany", "GNOME Web", "A small web browser" },
    { "falkon", "Falkon", "A small web browser, by KDE" },
    { "qutebrowser", "qutebrowser", "A web browser for the keyboard" },
    { "netsurf", "NetSurf", "A tiny web browser for simple pages" },
    { "thunderbird", "Thunderbird", "Mail, calendars and contacts, by the makers of Firefox" },
    { "evolution", "Evolution", "Mail, calendars and contacts" },
    { "geary", "Geary", "Mail, sorted by conversation" },
    { "claws-mail", "Claws Mail", "Fast mail for people who want to set everything themselves" },
    { "kmail", "KMail", "Mail, by KDE" },
    { "fractal", "Fractal", "Chats on Matrix" },
    { "nheko", "nheko", "Chats on Matrix" },
    { "neochat", "NeoChat", "Chats on Matrix" },
    { "dino", "Dino", "Chats and calls on Jabber" },
    { "gajim", "Gajim", "Chats on Jabber" },
    { "polari", "Polari", "Chat rooms on IRC" },
    { "konversation", "Konversation", "Chat rooms on IRC" },
    { "tuba", "Tuba", "Reads and writes on Mastodon" },
    { "mumble", "Mumble", "Talks with a group, for games" },
    { "qbittorrent", "qBittorrent", "Downloads torrents" },
    { "transmission-gtk", "Transmission", "Downloads torrents" },
    { "ktorrent", "KTorrent", "Downloads torrents" },
    { "deluge-gtk", "Deluge", "Downloads torrents" },
    { "filezilla", "FileZilla", "Copies files to and from servers" },
    { "nextcloud-client", "Nextcloud", "Keeps a folder the same on your own cloud" },
    { "remmina", "Remmina", "Shows and controls another computer's screen" },
    { "krdc", "KRDC", "Shows and controls another computer's screen" },
    { "wireshark", "Wireshark", "Looks into what goes over the network" },
};
static const struct known media[] = {
    { "vlc", "VLC", "Plays nearly every film and song" },
    { "mpv", "mpv", "Plays films, small and fast" },
    { "celluloid", "Celluloid", "Plays films, with buttons around mpv" },
    { "haruna", "Haruna", "Plays films" },
    { "totem", "Totem", "Plays films, by GNOME" },
    { "dragon", "Dragon Player", "Plays films, nothing else" },
    { "parole", "Parole", "Plays films and songs" },
    { "rhythmbox", "Rhythmbox", "A music collection, with radio and podcasts" },
    { "strawberry", "Strawberry", "A music collection" },
    { "elisa", "Elisa", "A music collection, easy to use" },
    { "lollypop", "Lollypop", "A music collection with covers" },
    { "quodlibet", "Quod Libet", "A very large music collection" },
    { "amberol", "Amberol", "Plays a folder of music" },
    { "audacious", "Audacious", "Plays music from lists" },
    { "deadbeef", "DeaDBeeF", "Plays music, with many formats" },
    { "audacity", "Audacity", "Records and cuts sound" },
    { "lmms", "LMMS", "Makes music with instruments and beats" },
    { "hydrogen", "Hydrogen", "A drum machine" },
    { "mixxx", "Mixxx", "Mixes music like a DJ" },
    { "musescore", "MuseScore", "Writes and plays sheet music" },
    { "kdenlive", "Kdenlive", "Cuts films on several tracks" },
    { "shotcut", "Shotcut", "Cuts films" },
    { "obs-studio", "OBS Studio", "Records the screen, and streams it" },
    { "handbrake-gtk", "HandBrake", "Turns films into other formats" },
    { "easytag", "EasyTAG", "Sets titles and artists of songs" },
    { "picard", "MusicBrainz Picard", "Finds the titles of songs by their sound" },
};
static const struct known games[] = {
    { "supertuxkart", "SuperTuxKart", "Kart races with Tux and his friends" },
    { "supertux", "SuperTux", "Jump and run with a penguin" },
    { "luanti", "Luanti", "Builds and explores worlds of blocks (it was called Minetest)" },
    { "wesnoth", "Battle for Wesnoth", "Fantasy battles, turn by turn" },
    { "openttd", "OpenTTD", "Railways, roads and money" },
    { "widelands", "Widelands", "Builds a small kingdom" },
    { "freeciv-client-gtk3", "Freeciv", "Leads a people from the stone age into space" },
    { "openrct2", "OpenRCT2", "RollerCoaster Tycoon 2, for those who have the game" },
    { "openmw", "OpenMW", "Morrowind, for those who have the game" },
    { "gzdoom", "GZDoom", "Doom and its many levels" },
    { "xonotic-sdl", "Xonotic", "A fast shooter for the arena" },
    { "pingus", "Pingus", "Leads penguins home, one task each" },
    { "enigma", "Enigma", "Puzzles with a marble" },
    { "lbreakout2", "LBreakout2", "Ball, paddle and bricks" },
    { "aisleriot", "AisleRiot Solitaire", "More than eighty card games for one" },
    { "kpat", "KPatience", "Card games for one" },
    { "gnome-chess", "Chess", "Chess against the computer or a friend" },
    { "gnome-mines", "Mines", "Finds the mines in a field" },
    { "gnome-sudoku", "Sudoku", "Numbers in nine by nine" },
    { "gnome-2048", "2048", "Joins the numbers up to 2048" },
    { "scummvm", "ScummVM", "Plays old adventure games" },
    { "dosbox-staging", "DOSBox Staging", "Plays games from the time of DOS" },
    { "retroarch", "RetroArch", "Plays the games of many old consoles" },
    { "mgba-qt", "mGBA", "Plays Game Boy Advance games" },
    { "ppsspp", "PPSSPP", "Plays PSP games" },
    { "dolphin-emu", "Dolphin Emulator", "Plays GameCube and Wii games" },
    { "melonds", "melonDS", "Plays Nintendo DS games" },
    { "moonlight-qt", "Moonlight", "Plays the games of your gaming PC on this computer" },
};
static const struct known learn[] = {
    { "gcompris-qt", "GCompris", "More than a hundred games to learn with, for children" },
    { "stellarium", "Stellarium", "The night sky as it is now" },
    { "marble", "Marble", "A globe and maps of the world" },
    { "gnome-maps", "Maps", "Street maps and routes, by GNOME" },
    { "kstars", "KStars", "The sky for people with a telescope" },
    { "kalzium", "Kalzium", "The table of the elements" },
    { "kgeography", "KGeography", "Learns countries and capitals" },
    { "qgis", "QGIS", "Makes and studies maps" },
    { "kicad", "KiCad", "Designs circuit boards" },
};
static const struct known tools[] = {
    { "thunar", "Thunar", "A file manager" },
    { "nautilus", "GNOME Files", "A file manager" },
    { "dolphin", "Dolphin", "A file manager with two sides" },
    { "pcmanfm-qt", "PCManFM-Qt", "A small file manager" },
    { "krusader", "Krusader", "A file manager with two sides for large jobs" },
    { "file-roller", "File Roller", "Opens and makes archives" },
    { "ark", "Ark", "Opens and makes archives" },
    { "baobab", "Disk Usage Analyzer", "Shows which folders are large" },
    { "filelight", "Filelight", "Shows which folders are large" },
    { "keepassxc", "KeePassXC", "Keeps your passwords in one locked file" },
    { "gnome-calculator", "GNOME Calculator", "Calculates, also money and units" },
    { "kcalc", "KCalc", "A scientific calculator" },
    { "qalculate-gtk", "Qalculate!", "Calculates with units, currencies and formulas" },
    { "galculator", "Galculator", "A small calculator" },
    { "gnome-clocks", "Clocks", "Alarms, a stopwatch and the time elsewhere" },
    { "gnome-weather", "Weather", "The weather of the next days" },
    { "gucharmap", "Character Map", "Finds every letter and sign" },
    { "font-manager", "Font Manager", "Looks at fonts and compares them" },
    { "gnome-font-viewer", "Fonts", "Looks at fonts" },
    { "gedit", "gedit", "A simple text editor" },
    { "mousepad", "Mousepad", "A simple text editor" },
    { "gnome-text-editor", "GNOME Text Editor", "A simple text editor" },
    { "foot", "foot", "A fast, plain terminal" },
    { "alacritty", "Alacritty", "A fast terminal" },
    { "kitty", "kitty", "A terminal with tabs and pictures" },
    { "konsole", "Konsole", "A terminal, by KDE" },
};
static const struct known code[] = {
    { "geany", "Geany", "Writes programs in a small, quick editor" },
    { "kate", "Kate", "An editor for text and programs" },
    { "kdevelop", "KDevelop", "Writes and debugs large programs" },
    { "gnome-builder", "GNOME Builder", "Writes programs for GNOME" },
    { "codeblocks", "Code::Blocks", "Writes programs in C and C++" },
    { "bluefish", "Bluefish", "Writes web pages and programs" },
    { "emacs-pgtk", "Emacs", "The editor that can be made into anything" },
    { "gvim", "gVim", "Vim in its own window" },
    { "meld", "Meld", "Compares files and folders side by side" },
    { "kdiff3", "KDiff3", "Compares and joins files" },
    { "gitg", "gitg", "Looks through the history of a git project" },
    { "sqlitebrowser", "DB Browser for SQLite", "Opens and edits SQLite databases" },
    { "ghex", "GHex", "Edits files byte by byte" },
    { "okteta", "Okteta", "Edits files byte by byte" },
};
static const struct known term[] = {
    { "htop", "htop", "Shows what runs, and how busy the computer is" },
    { "btop", "btop", "Shows how busy the computer is, with graphs" },
    { "mc", "Midnight Commander", "A file manager with two sides" },
    { "ncdu", "ncdu", "Finds out which folders are large" },
    { "nano", "nano", "A simple editor" },
    { "micro", "micro", "An editor with the usual keys" },
    { "vim", "Vim", "The editor for those who know it" },
    { "neovim", "Neovim", "Vim, made new" },
    { "helix", "Helix", "A modern editor for programs" },
    { "tmux", "tmux", "Several terminals in one, that stay when you leave" },
    { "screen", "screen", "Several terminals in one, that stay when you leave" },
    { "fish", "fish", "A shell that helps while you type" },
    { "zsh", "Zsh", "A shell with many settings" },
    { "fastfetch", "Fastfetch", "Shows this computer in a few lines" },
    { "ffmpeg", "FFmpeg", "Turns films and sound into other formats" },
    { "yt-dlp", "yt-dlp", "Downloads films from web pages" },
    { "imagemagick", "ImageMagick", "Changes many pictures at once" },
    { "exiftool", "ExifTool", "Reads and changes what a photo knows about itself" },
    { "mediainfo", "MediaInfo", "Tells what is inside a film or song" },
    { "cmus", "cmus", "Plays music in the terminal" },
    { "weechat", "WeeChat", "Chat rooms on IRC" },
    { "irssi", "irssi", "Chat rooms on IRC" },
    { "aria2", "aria2", "Downloads files, in several pieces at once" },
    { "wget", "wget", "Downloads files" },
    { "curl", "curl", "Talks to web servers" },
    { "rsync", "rsync", "Copies folders, and only what changed" },
    { "rclone", "rclone", "Copies files to and from cloud storage" },
    { "syncthing", "Syncthing", "Keeps folders the same on several computers" },
    { "restic", "restic", "Backups, small and locked" },
    { "borgbackup", "BorgBackup", "Backups, small and locked" },
    { "openssh-client-default", "OpenSSH", "Signs in to other computers safely: ssh, scp, sftp; git@ remotes" },
    { "nmap", "Nmap", "Finds computers and services on a network" },
    { "mtr", "mtr", "Shows the way to another computer" },
    { "iperf3", "iperf3", "Measures how fast a network is" },
    { "ripgrep", "ripgrep", "Searches text in many files, very fast" },
    { "fd", "fd", "Finds files by name" },
    { "fzf", "fzf", "Finds a line while you type" },
    { "less", "less", "Pages through long text, forwards and back" },
    { "bat", "bat", "Shows files in colour" },
    { "eza", "eza", "Lists files in colour" },
    { "tree", "tree", "Lists a folder as a tree" },
    { "file", "file", "Tells what kind of data a file holds" },
    { "jq", "jq", "Reads and changes JSON" },
    { "7zip", "7-Zip", "Opens and makes archives" },
    { "zip", "zip", "Makes ZIP archives" },
    { "unzip", "unzip", "Opens ZIP archives" },
    { "tig", "tig", "Looks through the history of a git project" },
    { "lazygit", "lazygit", "git with a few keys" },
    { "python3", "Python 3.14", "Alpine's Python, for the programs that need it" },
    { "nodejs", "Node.js", "Runs programs in JavaScript" },
    { "npm", "npm", "Fetches packages for Node.js" },
    { "go", "Go", "Google's programming language" },
    { "rust", "Rust", "A programming language for safe, fast programs" },
    { "cargo", "Cargo", "Builds programs in Rust" },
    { "gcc", "GCC", "Compiles programs in C" },
    { "g++", "G++", "Compiles programs in C++" },
    { "make", "make", "Builds programs step by step" },
    { "cmake", "CMake", "Sets up how a program is built" },
    { "meson", "Meson", "Sets up how a program is built" },
    { "gdb", "GDB", "Finds out why a program stops" },
    { "perl", "Perl", "A programming language for text" },
    { "ruby", "Ruby", "A programming language that reads well" },
    { "lua5.4", "Lua", "A small programming language" },
    { "sqlite", "SQLite", "A database in one file" },
    { "octave", "GNU Octave", "Calculates with matrices, like MATLAB" },
    { "R", "R", "Statistics" },
    { "gnuplot", "gnuplot", "Draws curves and charts" },
    { "graphviz", "Graphviz", "Draws diagrams from text" },
    { "nethack", "NetHack", "The old game of dungeons" },
    { "cmatrix", "cmatrix", "Green letters rain down the terminal" },
    { "sl", "sl", "A train, for those who mistype ls" },
};

static const struct { const struct known *v; int n; } all[] = {
    [SK_PICS] = { pics, KARRAY_SIZE(pics) }, [SK_OFFICE] = { office, KARRAY_SIZE(office) }, [SK_NET] = { net, KARRAY_SIZE(net) },
    [SK_MEDIA] = { media, KARRAY_SIZE(media) }, [SK_GAMES] = { games, KARRAY_SIZE(games) }, [SK_LEARN] = { learn, KARRAY_SIZE(learn) },
    [SK_TOOLS] = { tools, KARRAY_SIZE(tools) }, [SK_CODE] = { code, KARRAY_SIZE(code) }, [SK_TERM] = { term, KARRAY_SIZE(term) },
};

/* where each one is: the page asks for all 28,000 packages of the catalog at every letter that is typed.  Two threads that
 * fill it at the same moment write the same */
#define SLOTS 1024
static uint16_t slot[SLOTS];                      /* kind * 256 + its place in the kind, + 1; 0 none */
static int ready;

static uint32_t hash(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    return h ^ h >> 15;
}

static void fill(void)
{
    for (int k = 0; k < (int)KARRAY_SIZE(all); k++)
        for (int i = 0; i < all[k].n; i++) {
            uint16_t me = (uint16_t)(k * 256 + i + 1);
            uint32_t h = hash(all[k].v[i].pkg) % SLOTS;
            while (slot[h] && slot[h] != me) h = (h + 1) % SLOTS;
            slot[h] = me;
        }
    __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
}

int sw_name_known(const char *pkg, const char **human, const char **line, int *kind)
{
    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) fill();
    for (uint32_t h = hash(pkg) % SLOTS; slot[h]; h = (h + 1) % SLOTS) {
        int k = (slot[h] - 1) / 256, i = (slot[h] - 1) % 256;
        const struct known *x = &all[k].v[i];
        if (strcmp(x->pkg, pkg)) continue;
        if (human) *human = x->human;
        if (line) *line = x->line;
        if (kind) *kind = k;
        return i + 1;
    }
    return 0;
}
