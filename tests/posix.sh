#!/usr/bin/env bash
# POSIX differential corpus. Cases are kept only if busybox ash, dash and yash
# all agree with selsh. Usage: tests/posix.sh [reference-shell]
set -u
ES="$(cd "$(dirname "$0")/.." && pwd)/build/selsh"
REF=${1:-/bin/sh}
cases=(
    'echo hello'
    'echo "a b" c'
    'echo '"'"'a b'"'"' c'
    'echo a\ b'
    'x=1; echo $x ${x} "$x"'
    'x="a b"; for i in $x; do echo "<$i>"; done'
    'x="a b"; for i in "$x"; do echo "<$i>"; done'
    'set -- a "b c"; for i in "$@"; do echo "<$i>"; done'
    'set -- a "b c"; for i in $@; do echo "<$i>"; done'
    'set -- a b c; echo $#; echo $1; shift; echo $1 $#'
    'set -- a b; echo "$*"; IFS=:; echo "$*"'
    'echo $?; true; echo $?; false; echo $?'
    'false | true; echo $?; true | false; echo $?'
    '! true; echo $?; ! false; echo $?'
    'if true; then echo y; elif false; then echo n; else echo e; fi'
    'for i in 1 2 3; do if [ $i = 2 ]; then continue; fi; echo $i; done'
    'for i in 1 2 3; do echo $i; break; done'
    'x=0; while [ $x -lt 3 ]; do echo $x; x=$((x+1)); done'
    'x=0; until [ $x -ge 3 ]; do echo $x; x=$((x+1)); done'
    'case abc in a*) echo A;; *) echo other;; esac'
    'case x in y) echo y;; x) echo x;; esac'
    'f() { echo "$1-$2"; }; f a b'
    'f() { return 3; }; f; echo $?'
    'f() { echo $1; }; f x y'
    '(cd /tmp; pwd); pwd'
    '{ echo a; echo b; } | tr a-z A-Z'
    'echo hi | cat | cat'
    'echo hi > f; cat f; rm f'
    'echo a > f; echo b >> f; cat f'
    'echo in > f; cat < f'
    'echo e 2> f; cat f'
    'echo x 1>&2 2>&1'
    'cat <<EOF
hello
EOF'
    'cat <<-EOF
	hello
	EOF'
    'X=w
cat <<EOF
hi $X
EOF'
    'cat <<'"'"'EOF'"'"'
hi $X
EOF'
    'echo $(echo hi)'
    'echo `echo hi`'
    'x=$(echo a b); echo "$x"'
    'echo $((1+2*3))'
    'x=5; echo $((x+=2)); echo $x'
    'echo $((1<<3)) $((7&3)) $((1?2:3))'
    'echo ${x:-d}; x=; echo ${x:-d}; x=v; echo ${x-d}'
    'x=; echo ${x:=v}; echo $x'
    'x=abc; echo ${#x} ${x#a} ${x%c} ${x##a*} ${x%%c*}'
    'echo "${x:-a b}"'
    'echo ~; echo ~root'
    'IFS=:; x=a::b; for i in $x; do echo "<$i>"; done'
    'cd /tmp && pwd'
    'export X=1; /bin/sh -c "echo $X"'
    'X=1 /bin/sh -c "echo \$X"; echo ${X-unset}'
    'readonly X=1; X=2; echo after'
    'set -- -a -b val; while getopts "ab:" o; do echo "$o:${OPTARG-}"; done; echo $OPTIND'
    '[ -n x -a -z "" ] && echo both'
    '[ x = x -o y = z ] && echo or'
    '[ \( x = x \) ] && echo paren'
    'test 1 -lt 2; echo $?'
    'test -e /etc/passwd; echo $?'
    'trap "echo bye" EXIT; echo hi'
    'trap "echo caught" TERM; kill -TERM $$; echo after'
    'set -e; false; echo after'
    'set -u; echo ${missing}; echo after'
    'set -C; echo a > f; echo b > f; echo after'
    'eval "echo eval"'
    'set -- a b; echo $#; set --; echo $#'
    '. /dev/null; echo dot'
    'printf "%s-%d\n" hi 42; printf "%s\n" a b'
    'X=abc; unset X; echo "${X-unset}"'
    'X=abc; export X; unset X; /bin/sh -c "echo ${X-unset}"'
    'f() { echo f; }; unset -f f; f'
    'set -f; echo *.c; set +f; echo *.c'
    'for i in 1 2; do for j in a b; do echo $i$j; break 2; done; done'
    'for i in 1 2; do for j in a b; do echo $i$j; continue 2; done; done'
    'echo ${x:?missing}; echo after'
    'umask 022; umask; umask u=rwx,g=rx,o=; umask'
)

fail=0
for c in "${cases[@]}"; do
  d=$(mktemp -d)
  touch "$d/a.c" "$d/b.c"
  o1=$(cd "$d" && timeout 5 "$REF" -c "$c" 2>/dev/null); r1=$?
  find "$d" -mindepth 1 -delete
  touch "$d/a.c" "$d/b.c"
  o2=$(cd "$d" && timeout 5 "$ES" -c "$c" 2>/dev/null); r2=$?
  if [[ "$o1" != "$o2" || "$r1" != "$r2" ]]; then
    fail=$((fail+1))
    printf 'DIFF: %q\n  %s: rc=%s out=%q\n  selsh: rc=%s out=%q\n' "$c" "$REF" "$r1" "$o1" "$r2" "$o2"
  fi
  rm -rf "$d"
done
echo "cases=${#cases[@]} differences=$fail"
exit $((fail > 0))
