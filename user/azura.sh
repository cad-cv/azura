# Interactive Bash setup, installed as /etc/bash/azura.sh. Login shells get it
# from /etc/profile, others from the system bashrc of our Bash or Alpine's.
# Prompt: [time] user@Azura directory (git branch) [exit status] #
case $- in *i*) ;; *) return ;; esac

# Values only. PS1 names these variables, so a hostile branch name or
# directory is shown but never expanded as shell code.
__azura_prompt() {
    local status=$? dir=$PWD head=
    __azura_git= __azura_status=
    [ "$status" = 0 ] || __azura_status=" [exit $status]"
    while [ -n "$dir" ]; do
        if [ -r "$dir/.git/HEAD" ]; then
            read -r head 2>/dev/null <"$dir/.git/HEAD"
            case $head in
            'ref: refs/heads/'*) head=${head#ref: refs/heads/} ;;
            *) head=${head:0:7} ;;
            esac
            __azura_git=" (${head//[^[:print:]]/})"
            break
        fi
        dir=${dir%/*}
    done
}
PROMPT_COMMAND=__azura_prompt
# The static Bash finds no terminal database. Without this description it
# scrolls long lines sideways instead of wrapping them.
[ "$TERM" != vt100 ] || export TERMCAP='vt100:co#80:li#24:am:xn:cr=^M:do=^J:le=^H:nd=\E[C:up=\E[A:ce=\E[K:cd=\E[J:cl=\E[H\E[J:'
# The test drivers wait for the final "# " and expect nothing after it.
PS1='\[\e[2m\][\t]\[\e[0m\] \[\e[1;32m\]\u\[\e[0m\]@\[\e[1;36m\]Azura\[\e[0m\] \[\e[1;34m\]\w\[\e[33m\]${__azura_git}\[\e[31m\]${__azura_status}\[\e[0m\] \$ '
PS2='> '
set +H
# Its escape sequences would precede the output of every command on serial.
bind 'set enable-bracketed-paste off'
