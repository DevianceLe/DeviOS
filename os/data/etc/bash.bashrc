# /etc/bash.bashrc -- every interactive bash reads this first (then ~/.bashrc).
# Your own changes go in ~/.bashrc.
case $- in *i*) ;; *) return ;; esac

# the window's size after each command; history kept across Terminals
shopt -s checkwinsize histappend cmdhist
HISTFILE=~/.bash_history
HISTSIZE=1000
HISTFILESIZE=5000
HISTCONTROL=ignoreboth

# the prompt in DeviOS's colours: lilac user@host, blue folder; the last
# command's status in red when it failed.  Every line goes to the history
# file at once, so a closed window loses nothing.
__dv_prompt() {
    local s=$?
    history -a
    if [ "$s" -ne 0 ]; then __dv_st=$'\001\e[91m\002'"[$s]"$'\001\e[0m\002 '; else __dv_st=; fi
}
PROMPT_COMMAND=__dv_prompt
PS1='${__dv_st}\[\e[1;95m\]${USER:-\u}@\h\[\e[0m\]:\[\e[1;94m\]\w\[\e[0m\]$ '
PS2='\[\e[95m\]>\[\e[0m\] '

alias ll='ls -l' la='ls -A' l='ls -CF'

# help: bash's own commands, then every program of the OS (as the built-in
# shell's help shows them); help NAME: bash's help, or the program's manual
help() {
    if [ $# -eq 0 ]; then
        builtin help
        printf '\nPrograms of DeviOS (man NAME, NAME --help):\n'
        man -k ''
    elif builtin help "$@" >/dev/null 2>&1; then
        builtin help "$@"
    else
        man "$@"
    fi
}
