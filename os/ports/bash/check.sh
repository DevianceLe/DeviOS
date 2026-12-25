# ports/bash/check.sh -- the self-build's bash-check: the OS-built bash, in the OS (exit 1 on a wrong answer)
fail=0
t() { if [ "$2" = "$3" ]; then echo "ok   $1"; else echo "FAIL $1: got '$2', want '$3'"; fail=1; fi; }
a=(one two three); t array "${a[1]} ${#a[@]}" "two 3"
f() { echo $(( $1 * 2 )); }; t function "$(f 21)" 42
t pipe "$(printf 'b\na\nc\n' | sort | tr -d '\n')" abc
t subshell "$( (exit 3); echo $? )" 3
x=out; (x=in); t scope "$x" out
echo redir > /tmp/.bash-check.$$; read -r r < /tmp/.bash-check.$$; rm -f /tmp/.bash-check.$$; t redirect "$r" redir
t float "$(printf '%.2f %g' 7.5 0.25)" "7.50 0.25"
t procsub "$(cat <(echo ps))" ps
t heredoc "$(cat <<X
h$((1+1))
X
)" h2
echo "bash-check: $BASH_VERSION $([ $fail = 0 ] && echo ok || echo FAILED)"
exit $fail
