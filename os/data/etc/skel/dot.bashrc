# ~/.bashrc -- your own bash settings, read by every interactive bash after
# /etc/bash.bashrc (which sets the history, the prompt and `help`).
# (DeviOS put this file here from /etc/skel/dot.bashrc; it is yours now.)

# The prompt: $USER you (every program runs with root's rights, so \u says root),
# \h host, \w folder; \e[...m colours (95 lilac, 94 blue,
# 96 cyan, 92 green, 93 yellow, 91 red; 1; bold).  ${__dv_st} is the failed
# command's status.
PS1='${__dv_st}\[\e[1;95m\]${USER:-\u}@\h\[\e[0m\]:\[\e[1;94m\]\w\[\e[0m\]$ '

# Your aliases and functions:
# alias ..='cd ..'
# mkcd() { mkdir -p "$1" && cd "$1"; }
