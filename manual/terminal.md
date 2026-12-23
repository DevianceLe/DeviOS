# Terminal, the shell and the commands

- [Basics](#basics)
- [Shell syntax](#shell-syntax)
- [Expansion](#expansion)
- [Redirection](#redirection)
- [Jobs](#jobs)
- [Editing the command line](#editing-the-command-line)
- [Startup files and variables](#startup-files-and-variables)
- [Shell options](#shell-options)
- [Built-in commands](#built-in-commands)
- [Commands: files](#commands-files)
- [Commands: text](#commands-text)
- [Commands: system](#commands-system)
- [Commands: network](#commands-network)
- [Commands: apps](#commands-apps)
- [Commands: kernel and hardware](#commands-kernel-and-hardware)
- [Differences from other systems](#differences-from-other-systems)

## Basics

The shell is `dvsh`, a POSIX-style shell. `/bin/sh` points to it. The source is in [system/user/term/](../system/user/term/).

```sh
help            # the list of commands
man ls          # what one command does
man -k sort     # commands about a word
ls --help       # the short usage; --help must be the only argument
```

Most commands are inside `dvsh` itself. Their files in `/usr/bin` are one-line stubs that name it. `dvsh --list` prints
all of them.

The `$` line is the prompt: `user@devios:~$` shows the user, the computer and the folder.

You have full rights over the whole system. `id` says `user`, but nothing checks permissions, and new files belong to
`root`. `rm` refuses to delete `/`.

## Shell syntax

| Form | Meaning |
|---|---|
| `a; b` | `a`, then `b` |
| `a & b` | `a` in the background |
| `a \| b` | The output of `a` into `b` |
| `a && b`, `a \|\| b` | `b` if `a` worked, `b` if `a` failed |
| `! a` | Turns success into failure and back |
| `time a` | Runs `a`, then prints real, user and system time |
| `( list )` | In a subshell: changes of folder and variables don't leave it |
| `{ list; }` | A group in the same shell |
| `if a; then b; elif c; then d; else e; fi` | Condition |
| `while a; do b; done`, `until a; do b; done` | Loops |
| `for x in 1 2 3; do echo $x; done` | A loop over words. Without `in`, over the arguments |
| `case $x in a\|b) ... ;; *) ... ;; esac` | Choice by pattern. `(a)` works too |
| `name() { list; }` | A function. `local` makes its own variables |
| `# text` | A comment |

Quoting: `'single'` keeps everything as it is. `"double"` still expands `$` and backquotes. `\` protects one character.

A command line can be up to 4096 characters long.

**Not supported:** `[[ ]]`, `function`, arrays, brace expansion (`{a,b}`), here-strings (`<<<`), `&>`, process substitution
(`<( )`), and `**` in arithmetic.

## Expansion

| Form | Result |
|---|---|
| `~`, `~user` | Home folder |
| `$name`, `${name}` | The variable |
| `${name:-word}`, `${name-word}` | `word` if it is not set. With `:`, also if it is empty |
| `${name:=word}`, `${name=word}` | The same, and sets it |
| `${name:?word}`, `${name?word}` | Error with `word` if it is not set |
| `${name:+word}`, `${name+word}` | `word` if it is set |
| `${#name}` | Length |
| `${name#pat}`, `${name##pat}` | Without the shortest, longest match at the start |
| `${name%pat}`, `${name%%pat}` | Without the shortest, longest match at the end |
| `$(command)`, `` `command` `` | The output of a command |
| `$((1 + 2))` | Arithmetic: 64-bit whole numbers, C operators, `0x10`, `010` |
| `*`, `?`, `[abc]`, `[a-z]`, `[!a]`, `[[:digit:]]` | File names. Without a match the pattern stays as it is |

| Variable | Value |
|---|---|
| `$?` | Exit status of the last command |
| `$$` | Process number of the shell |
| `$!` | Process number of the last background command |
| `$#`, `$*`, `$@`, `$1` | Number of arguments, all of them, the first |
| `$0` | Name of the script or shell |
| `$-` | The shell options that are on |

```sh
f=/tmp/photo.tar.gz
echo ${f##*/} ${f%.gz} ${#f}      # photo.tar.gz /tmp/photo.tar 17
```

## Redirection

| Form | Meaning |
|---|---|
| `< file` | Input from a file |
| `> file`, `>\| file` | Output to a file. `>\|` also with `set -C` |
| `>> file` | Adds to a file |
| `<> file` | Reads and writes |
| `2> file` | Any number can stand in front: 2 is the error output |
| `2>&1` | Error output to the same place as the output |
| `<&3`, `>&3`, `3>&-` | Copies or closes a descriptor |
| `<< END` | The following lines, up to `END`, are the input. `<< 'END'` expands nothing. `<<-` drops tabs at the start of lines |

`exec > file` redirects the shell itself.

## Jobs

| Action | How |
|---|---|
| Start in the background | `sleep 100 &` |
| Stop the running command | Ctrl+C |
| Pause it | Ctrl+Z |
| List jobs | `jobs`, `jobs -p` for process numbers |
| Continue in the background, foreground | `bg`, `fg` |
| Name a job | `%1`, `%name`, `%%` or `%+` for the current one |
| Wait for a job | `wait`, `wait %1` |
| End a job | `kill %1` |

A shell can have 32 jobs with 16 processes each. Use `kill %1` only at the prompt: in a script it ends the script itself. Use
`kill $!` there.

## Editing the command line

| Keys | Action |
|---|---|
| Left, Right, Ctrl+B, Ctrl+F | One character |
| Ctrl+Left, Ctrl+Right, Alt+B, Alt+F | One word |
| Home, End, Ctrl+A, Ctrl+E | Start, end of the line |
| Backspace, Delete, Ctrl+D | Delete. Ctrl+D on an empty line closes the shell |
| Ctrl+W | Delete the word before the cursor |
| Ctrl+U, Ctrl+K | Delete to the start, to the end |
| Up, Down, Ctrl+P, Ctrl+N | History |
| Tab | Completes a command or file name. Twice lists the choices |
| Ctrl+L | Clears the screen |
| Ctrl+C | Drops the line |

Your browser may take Ctrl+W, Ctrl+N and others for itself: see [using.md](using.md#keyboard-shortcuts).

The history holds 500 lines, in `~/.sh_history`. Repeated lines, and lines that start with a space, are left out.

## Startup files and variables

A login shell, which is what Terminal starts, reads `/etc/profile` and then `~/.profile`. Any interactive shell then reads the file
named in `$ENV`.

[/etc/profile](../system/data/etc/profile) sets the prompt and the aliases `ll` (`ls -l`), `la` (`ls -A`) and `l` (`ls -CF`), and prints
`/etc/motd`.

| Variable | Use |
|---|---|
| `PATH` | Where commands are looked for: `/bin:/usr/bin` |
| `HOME` | `/home/user` |
| `PS1`, `PS2`, `PS4` | Prompt, prompt for further lines, prefix of `set -x` |
| `IFS` | Characters that separate words |
| `CDPATH` | More places where `cd` looks |
| `ENV` | A file that interactive shells read |
| `PAGER`, `EDITOR` | `more`, `edit` |
| `TERM`, `COLORTERM` | `xterm-256color`, `truecolor` |

In `PS1`: `\u` user, `\h` or `\H` computer, `\w` folder, `\W` last part of it, `\$` the sign, `\n` new line, `\e` Escape,
`\[` and `\]` around colour codes.

```sh
PS1='\e[36m\w\e[0m \$ '
```

## Shell options

Start: `sh [-eufvxCn] [-o NAME] [-c COMMAND [NAME [ARG...]] | FILE [ARG...]]`. `-i` makes the shell interactive, `-l` a login shell, `-s`
reads commands from the input.

`set -X` turns an option on, `set +X` turns it off:

| Option | Name | Meaning |
|---|---|---|
| `-e` | errexit | End when a command fails |
| `-u` | nounset | An unset variable is an error |
| `-x` | xtrace | Print each command before it runs |
| `-v` | verbose | Print the input as it is read |
| `-f` | noglob | No file name patterns |
| `-C` | noclobber | `>` doesn't overwrite files |
| `-n` | noexec | Only check the syntax |
| `-m` | monitor | Job control |
| `-a` | allexport | Export every variable that is set (`set -o` leaves it out of its list) |

## Built-in commands

| Command | What it does | Example |
|---|---|---|
| `:` | Nothing, successfully | `while :; do sleep 1; done` |
| `. FILE`, `source FILE` | Runs a file in this shell | `. ~/.profile` |
| `[ ... ]`, `test ...` | [Checks a condition](#test) | `[ -f /etc/motd ] && echo yes` |
| `alias [NAME=TEXT]` | Sets or lists aliases | `alias h=history` |
| `bg [%JOB]` | Continues a job in the background | `bg %1` |
| `break [N]`, `continue [N]` | Leaves, or goes on with, a loop | `break 2` |
| `cd [-L\|-P] [DIR\|-]` | Changes the folder. `-` is the last one | `cd /usr/share` |
| `command [-p] NAME`, `command -v NAME`, `command -V NAME` | Runs a command without functions; says what it is | `command -v ls` |
| `echo [-neE] TEXT` | Prints. `-n` no new line, `-e` escapes on, `-E` off | `echo -e 'a\tb'` |
| `eval TEXT` | Runs text as a command | `eval "x=5"` |
| `exec [COMMAND]` | Runs a command in place of the shell, or applies redirections | `exec > /tmp/out` |
| `exit [N]` | Ends the shell | `exit 1` |
| `export [-p] [NAME[=VALUE]]` | Gives variables to programs | `export LANG=C` |
| `false`, `true` | Failure, success | `true && echo ok` |
| `fg [%JOB]` | Brings a job to the front | `fg` |
| `getopts OPTS NAME` | Reads options in a script | `while getopts ab: o; do echo $o; done` |
| `hash` | Accepted, does nothing | `hash -r` |
| `help` | Lists the commands | `help` |
| `history` | Shows the history | `history \| tail -5` |
| `jobs [-p]` | Lists jobs | `jobs` |
| `kill [-SIGNAL] PID\|%JOB`, `kill -l` | Sends a signal; lists the names | `kill -9 42` |
| `let EXPR` | Arithmetic | `let x=3*4` |
| `local NAME[=VALUE]` | A variable of a function | `local i=0` |
| `printf FORMAT [ARG]` | [Formatted output](#printf) | `printf '%04d\n' 7` |
| `pwd` | Prints the folder | `pwd` |
| `read [-r] [-p PROMPT] NAME...` | Reads a line. `-r` keeps `\` | `read -p 'Name? ' n` |
| `readonly [-p] [NAME[=VALUE]]` | A variable that can't change | `readonly A=1` |
| `return [N]` | Leaves a function | `return 0` |
| `set [OPTIONS] [-- ARG...]` | Sets [options](#shell-options) or arguments; alone lists the variables | `set -- a b c` |
| `shift [N]` | Drops the first arguments | `shift` |
| `times` | Processor time. Always shows zeros | `times` |
| `trap [COMMAND SIGNAL...]` | Runs a command on a signal or at `EXIT` | `trap 'rm /tmp/x' EXIT` |
| `type NAME` | Says what a name is | `type cd` |
| `ulimit` | Prints `unlimited` | `ulimit` |
| `umask [-S] [MODE]` | Rights that new files don't get. Octal only | `umask 077` |
| `unalias NAME` | Removes an alias | `unalias ll` |
| `unset [-f\|-v] NAME` | Removes a variable or function | `unset x` |
| `wait [PID\|%JOB]` | Waits for background commands | `wait` |

### test

| Check | True if |
|---|---|
| `-e`, `-f`, `-d` | It exists, is a file, is a folder |
| `-h`, `-L`, `-p`, `-S`, `-b`, `-c` | Symbolic link (`-h`, `-L`), pipe, socket, block device, character device |
| `-s` | It is not empty |
| `-r`, `-w`, `-x`, `-u`, `-g`, `-k` | The mode has that bit |
| `-O`, `-G` | It belongs to you, to your group |
| `-t N` | Descriptor N is a terminal |
| `A -nt B`, `A -ot B`, `A -ef B` | A is newer, older, the same file |
| `-z TEXT`, `-n TEXT` | Empty, not empty |
| `=`, `==`, `!=`, `<`, `>` | Text comparison |
| `-eq`, `-ne`, `-lt`, `-le`, `-gt`, `-ge` | Number comparison |
| `!`, `-a`, `-o`, `( )` | Not, and, or, group |

### printf

`%d %i %u %x %X %o %c %s %b %f %F %e %g %G %%`, with the flags `-`, `+`, space, `#`, `0`, and a width and precision that can be `*`.
Fractions have at most 9 places. `%e` and `%g` print a plain number, without an exponent.

## Commands: files

In the tables below, `...` means one or more. Without a FILE, or with `-`, text commands read their input.

| Command | What it does and its options | Example |
|---|---|---|
| `ls [FILE...]` | Lists files. `-l` details, `-a` hidden too, `-A` without `.` and `..`, `-h` readable sizes, `-R` subfolders, `-1` one per line, `-d` the folder itself, `-t` by time, `-S` by size, `-r` reversed, `-F` marks the type, `-C` columns | `ls -lh /usr/bin` |
| `cat [FILE...]` | Prints files. `-n` numbers the lines | `cat /etc/motd` |
| `cp SOURCE... DEST` | Copies. `-r`, `-R`, `-a` folders too, `-i` ask, `-f` force, `-n` never overwrite, `-v` say what is done, `-p` keep mode and times | `cp -r a b` |
| `mv SOURCE... DEST` | Moves or renames. `-i` ask, `-f` force, `-n` never overwrite, `-v` say what is done | `mv old.txt new.txt` |
| `rm FILE...` | Deletes. `-r`, `-R` folders too, `-f` no questions, `-i` ask, `-v` say what is done | `rm -r /tmp/a` |
| `mkdir DIR...` | Makes folders. `-p` parents too, `-v` say what is done, `-m MODE` octal rights | `mkdir -p a/b/c` |
| `rmdir DIR...` | Deletes empty folders. `-p` parents too | `rmdir a/b/c` |
| `touch FILE...` | Makes files, or sets their time to now. `-c` doesn't make new ones | `touch note.txt` |
| `ln -s TARGET [LINK]` | Makes a symbolic link. `-f` replaces. There are no hard links | `ln -s /tmp t` |
| `basename NAME [SUFFIX]` | The last part of a path | `basename /a/b.txt .txt` |
| `dirname NAME` | A path without its last part | `dirname /a/b.txt` |
| `realpath FILE...` | The full path without links | `realpath /bin/sh` |
| `readlink FILE...` | Where a link points. `-f` follows all links | `readlink /bin/sh` |
| `stat FILE...` | Size, type, rights and times | `stat /etc/motd` |
| `file FILE...` | Says what kind of file it is | `file /usr/bin/ls` |
| `chmod MODE FILE...` | Changes the rights: `755`, `u+x`. `-R` folders too, `-v` say what is done | `chmod +x run.sh` |
| `du [FILE...]` | Space used. `-s` total only, `-h` readable, `-a` files too | `du -sh /usr` |
| `df` | Space of the file systems. `-h` readable | `df -h` |
| `mount [SOURCE DIR]` | Mounts a file system. Alone: lists them. `-t TYPE`, `-r` or `-o ro` read-only | `mount` |
| `umount DIR` | Unmounts it | `umount /mnt` |
| `sync` | Writes everything to disk | `sync` |
| `pwd` | Prints the current folder | `pwd` |
| `find [PATH...] [TEST...]` | [Searches for files](#find) | `find /etc -name '*.conf'` |

### find

| Part | Meaning |
|---|---|
| `-maxdepth N`, `-mindepth N` | How deep to look |
| `-name PATTERN`, `-iname PATTERN` | By name. `-iname` ignores upper and lower case |
| `-type T` | `f` file, `d` folder, `l` link, `c` or `b` device, `p` pipe |
| `-size [+-]N[ckMG]` | Size: more (`+`) or less (`-`) than N |
| `-newer FILE` | Changed after FILE |
| `-print` | Prints the path. This is the default |
| `-exec COMMAND {} \;` | Runs a command for each file |
| `-delete` | Deletes files. Folders stay, because they are visited before what is in them |
| `!`, `-not`, `-o`, `-a`, `( )` | Not, or, and, group |

```sh
find /usr -type f -size +100k -exec ls -lh {} \;
```

## Commands: text

| Command | What it does and its options | Example |
|---|---|---|
| `head [FILE...]` | The first 10 lines. `-n N` or `-N` lines, `-c N` bytes, `-q` no names, `-v` names | `head -3 /etc/profile` |
| `tail [FILE...]` | The last 10 lines. `-n N`, `-N` lines, `-n +N` from line N, `-c N` bytes, `-q` no names. There is no `-f` | `dmesg \| tail -5` |
| `wc [FILE...]` | Counts. `-l` lines, `-w` words, `-c` bytes, `-m` characters | `wc -l /etc/passwd` |
| `sort [FILE...]` | Sorts lines. `-r` reversed, `-n` by number, `-u` each once, `-f` ignore case, `-t C` separator, `-k F[,F]` key field (up to 4 keys, with `n`, `r`, `f`, `b` after the number), `-o FILE` output | `sort -t : -k 3n /etc/passwd` |
| `uniq [FILE]` | Merges equal neighbour lines. `-c` count, `-d` only repeated, `-u` only single, `-i` ignore case | `sort a \| uniq -c` |
| `cut [FILE...]` | Takes parts of lines. `-f LIST` fields, `-d C` separator, `-s` skip lines without it, `-c LIST` characters, `-b LIST` bytes | `cut -d : -f 1 /etc/passwd` |
| `paste [FILE...]` | Joins lines of files. `-d LIST` separators, `-s` one file per line | `seq 3 \| paste -s -d +` |
| `tr SET1 [SET2]` | Replaces characters. `-d` delete, `-s` squeeze repeats, `-c` all others | `echo hi \| tr a-z A-Z` |
| `grep PATTERN [FILE...]` | [Finds lines](#grep-and-sed) | `grep -rn PATH /etc` |
| `sed SCRIPT [FILE...]` | [Edits text](#grep-and-sed) | `sed 's/a/b/g' x.txt` |
| `tee [FILE...]` | Copies the input to files and the output. `-a` add | `ls \| tee list.txt` |
| `xargs [COMMAND]` | Makes arguments from the input. `-n N` at most N each, `-I R` replaces R by each line, `-0` split at zero bytes | `ls \| xargs -n 1 echo` |
| `seq [FIRST [STEP]] LAST` | Counts. `-s SEP` separator, `-w` equal width | `seq 0 5 20` |
| `yes [TEXT]` | Prints a text again and again | `yes \| head -3` |
| `expr EXPRESSION` | Calculates and compares: `+ - * / %`, `< <= = != >= >`, `&`, `\|`, `:`, `length`, `substr`, `index`, `match` | `expr 6 \* 7` |
| `rev [FILE...]` | Turns each line around | `echo abc \| rev` |
| `fold [FILE...]` | Breaks long lines. `-w N` width, `-s` at spaces | `fold -s -w 40 /README.txt` |
| `nl [FILE...]` | Numbers the lines that are not empty | `nl /etc/profile` |
| `od [FILE...]` | Prints bytes in octal. `-c` characters, `-x` hexadecimal words, `-o` octal words, `-b` octal bytes | `echo hi \| od -c` |
| `hexdump [FILE...]` | Prints bytes in hexadecimal. `-C` with characters | `hexdump -C /etc/motd` |
| `xxd [FILE...]` | The same in another layout | `xxd /etc/hostname` |
| `base64 [FILE]` | Encodes. `-d` decodes, `-w N` line width | `echo hi \| base64` |
| `sha256sum [FILE...]` | Checksum | `sha256sum /README.txt` |
| `diff FILE1 FILE2` | Shows differences. `-u` with context, `-U N` N lines of it, `-q` only whether they differ | `diff -u a b` |
| `cmp FILE1 FILE2` | The first byte that differs. `-s` says nothing | `cmp a b` |
| `comm FILE1 FILE2` | Compares sorted files in three columns. `-1`, `-2`, `-3` hide one | `comm -12 a b` |
| `more [FILE...]` | Shows a page at a time. Space next page, Enter next line, `q` quits | `help \| more` |

### grep and sed

`grep`: `-i` ignore case, `-v` lines without it, `-n` line numbers, `-c` count, `-l` only names of files with it, `-L` without it,
`-r` or `-R` folders, `-E` extended patterns, `-F` plain text, `-w` whole words, `-o` only the match, `-q` say nothing, `-H` or `-h`
with or without file names, `-e PATTERN` a pattern (also several).

`sed`: `-n` print only on request, `-e SCRIPT`, `-f FILE` script from a file, `-i` change the file, `-E` or `-r` extended patterns.

| sed command | Meaning |
|---|---|
| `s/PATTERN/TEXT/FLAGS` | Replace. Flags: `g` all, a number, `p` print, `I` ignore case |
| `p`, `d`, `q`, `=` | Print, delete, quit, print the line number |
| `a`, `i`, `c` | Add after, add before, change |
| `y/abc/xyz/` | Replace characters |
| `h`, `H`, `g`, `G`, `x` | Copy to and from the hold space, swap |
| `n`, `N`, `P` | Next line, join the next line, print the first line |
| `{ }`, `!` | Group, not |

Addresses are line numbers, `$` (the last line), `/PATTERN/`, and ranges such as `2,5`. `D` works like `d`. There are no labels or jumps.

```sh
sed -n '/^alias/p' /etc/profile
```

## Commands: system

| Command | What it does and its options | Example |
|---|---|---|
| `ps` | Lists processes. `-e` all, `-f` details, `aux` with memory | `ps aux` |
| `kill` | See [built-in commands](#built-in-commands) | `kill -l` |
| `sleep N[smhd]` | Waits | `sleep 1.5` |
| `date` | Date and time. `-u` UTC, `-d @SECONDS` another time, `-s "YYYY-MM-DD HH:MM[:SS]"` or `-s @SECONDS` sets it, `+FORMAT` | `date '+%Y-%m-%d %H:%M'` |
| `uptime` | Time since the start. `-p` short | `uptime` |
| `uname` | System name. `-a` all, `-s` system, `-n` computer, `-r` release, `-v` version, `-m`, `-p`, `-i` processor, `-o` name of the OS | `uname -a` |
| `hostname [NAME]` | Shows or sets the computer's name | `hostname` |
| `whoami` | The user | `whoami` |
| `id` | User and group. `-u`, `-g` numbers, `-un` name | `id -un` |
| `env [NAME=VALUE...] [COMMAND]` | Shows the environment, or runs with a changed one. `-i` empty, `-u NAME` without it | `env A=1 sh` |
| `printenv [NAME]` | Shows the environment | `printenv PATH` |
| `clear`, `reset` | Clears the screen; resets the terminal | `clear` |
| `dmesg` | The kernel log. `-n LEVEL` what goes to the console, `-l LEVELS` only these, `-C` clear | `dmesg \| grep net` |
| `free` | Memory. `-h` readable, `-m` in MiB | `free -h` |
| `which NAME...` | Where a command is. `-a` all | `which sort` |
| `man NAME`, `man -k WORD` | A command's page; search | `man find` |
| `stty` | Terminal settings. `-a` all, `size`, `sane`, `raw`, `cooked`, `[-]echo`, `[-]icanon`, `[-]isig`, `[-]icrnl`, `[-]onlcr`, `min N`, `time N`, `rows N`, `cols N` | `stty size` |
| `poweroff` | Shuts down safely | `poweroff` |

Also as commands of their own: `echo`, `printf`, `test`, `true`, `false`. They work like the built-in ones.

## Commands: network

All but `ntpdate` are in the program `dvnet` ([source](../system/user/net/dvnet.c)). What they can reach depends on how you run the
page: see [emulator.md](emulator.md#the-network-inside-the-page).

| Command | What it does and its options | Example |
|---|---|---|
| `ip addr`, `ip link`, `ip route` | Shows addresses, cards, routes | `ip addr` |
| `ip link set DEV up\|down` | Switches a card on or off | `ip link set eth0 up` |
| `ip addr add A.B.C.D/N dev DEV` | Sets a fixed address | `ip addr add 10.0.2.50/24 dev eth0` |
| `ip addr dhcp dev DEV` | Asks for an address again | `ip addr dhcp dev eth0` |
| `ifconfig [-a \| DEV]` | Shows cards | `ifconfig eth0` |
| `ifconfig DEV up\|down`, `ifconfig DEV ADDR [netmask MASK]` | Changes a card | `ifconfig eth0 10.0.2.50` |
| `ping HOST` | Tests a connection. `-c N` how many, `-i S` seconds between, `-W S` how long to wait | `ping -c 3 10.0.2.2` |
| `host NAME` | Looks up a name | `host devios.web` |
| `nslookup NAME` | The same, and names the server | `nslookup example.com` |
| `internet-time install\|remove` | Adds or removes [Internet Time](#internet-time) | `internet-time install` |
| `ntpdate [SERVER]` | Sets the clock from a time server. [Not installed at first](#internet-time) | `ntpdate` |
| `ss`, `netstat` | Lists connections. `-t` TCP, `-u` UDP, `-n` numbers, `-a` all | `ss -ta` |

Inside the page only addresses that start with `10.` answer `ping`.

### Internet Time

`ntpdate` says "not found" until you install Internet Time with `internet-time install`. The clock is then set within seconds, and again every
hour. `internet-time remove` takes it away, and `internet-time` alone says whether it is installed. Without a SERVER it asks the one in the
`ntp=` line of `/etc/devios/clock.conf`, which is `pool.ntp.org`. It has no page in `man`.

## Commands: apps

| Command | What it does | Example |
|---|---|---|
| `app list` | The installed apps and their programs | `app list` |
| `app launch ID [ARG]` | Starts an app | `app launch editor /etc/motd` |
| `app restart ID` | Restarts it and keeps its state | `app restart files` |
| `app quit ID` | Closes it | `app quit files` |
| `app session` | Shows the saved session | `app session` |
| `app rescan` | Reads the `.desktop` files again | `app rescan` |
| `dv-open WHAT...`, `xdg-open WHAT...` | Opens files and addresses with their app | `dv-open http://devios.web/` |
| `open FILE` | Opens a file with its app | `open /README.txt` |
| `edit [FILE]` | Opens Editor | `edit note.txt` |
| `textview FILE` | Opens Editor read-only | `textview /etc/profile` |

`app` has four more forms for testing: `app update ID [OLD NEW]`, `app restore [FILE]`, `app drill` and `app hold MS`. See
[desktop.md](desktop.md#session).

## Commands: kernel and hardware

These are inside the kernel. It lists them in `/bin`.

| Command | What it does | Example |
|---|---|---|
| `lspci` | Devices on the PCI bus | `lspci` |
| `lsblk` | Disks and partitions | `lsblk` |
| `blkid` | File systems on disks. Prints nothing here | `blkid` |
| `irqstat` | Interrupts and how often they came | `irqstat` |
| `memstat [-a]` | Memory of each program: `RSS` mapped, `PRIV` its own, `SHARED`, `PSS` its share, `SWAP`. `-a` apps only | `memstat -a` |
| `memfg [PID \| NAME]` | Shows or sets the program that keeps its memory longest | `memfg` |
| `modlist` | Loaded kernel modules | `modlist` |
| `modinfo NAME \| FILE.ko` | About one module | `modinfo net` |
| `modload NAME \| FILE.ko` | Loads a module | `modload net` |
| `modunload NAME` | Removes it. Without `net` and `e1000` there is no network | `modunload e1000` |
| `modreload [-c] NAME [FILE.ko]` | Loads it again and keeps its state | `modreload net` |
| `ksym NAME \| FILE.c:NAME \| 0xADDRESS...` | Finds a kernel function or address | `ksym vfs_read_all` |
| `swapon [-s] [PATH]`, `swapoff PATH \| -a` | Uses a file or disk as swap, or stops it. `-s` shows them | `swapon -s` |
| `livepatch` | State of patches to the running kernel | `livepatch` |
| `blkfault status \| DISK ...` | Makes a disk fail on purpose, for tests | `blkfault status` |
| `poweroff` | Shuts down safely | `poweroff` |

`bootinstall`, `bootslot` and `coreswap` are for installed systems. They are [not of use here](README.md#what-is-not-in-this-repository).

## Differences from other systems

- `/etc/passwd` names `/bin/bash`, and `/bin/bash` is a link, but there is no bash. Use `sh`.
- `file` works, but `which file` and `type file` don't find it: it has no stub in `/usr/bin`.
- `mv` of a folder to another file system (for example from `/home` to `/tmp`) copies it and leaves the original.
- Not included: `curl`, `wget`, `vi`, `nano`, `cal`, `who`, `top`, `tar`, `gzip`, and a C compiler.
- There is no `reboot` command. Use the start menu.
