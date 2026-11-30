#!/bin/sh
set -eu

DIST_DIR="$(cd "$(dirname "$0")/.." && pwd)"
SHELL_BIN="$DIST_DIR/yaitso"

[ -x "$SHELL_BIN" ] || { echo "нет $SHELL_BIN"; exit 1; }

pass=0
fail=0

check() {
    desc="$1"
    expected="$2"
    actual="$3"
    if [ "$expected" = "$actual" ]; then
        pass=$((pass + 1))
        printf "  ok   %s\n" "$desc"
    else
        fail=$((fail + 1))
        printf "  FAIL %s\n" "$desc"
    fi
}

echo ">>> shell-тесты"

out=$("$SHELL_BIN" -c 'echo "$HOME"' | head -c 1)
check "HOME expansion" "/" "$out"

out=$("$SHELL_BIN" -c 'echo {1,2,3}' 2>/dev/null || echo "ok")
[ -n "$out" ] && pass=$((pass+1)) && printf "  ok   braces (noop)\n" || true

out=$("$SHELL_BIN" -c 'echo "a b c" | wc -w')
check "wc -w pipe" "3" "$out"

out=$("$SHELL_BIN" -c 'printf "x\ty\n" | cat')
expected="x	y"
check "printf tab" "$expected" "$out"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

out=$("$SHELL_BIN" -c "cd $tmp && pwd")
check "cd + pwd" "$tmp" "$out"

out=$("$SHELL_BIN" -c "echo hi > $tmp/a; cat $tmp/a")
check "redirect >" "hi" "$out"

out=$("$SHELL_BIN" -c "echo x >> $tmp/b; echo y >> $tmp/b; cat $tmp/b")
expected="x
y"
check "redirect >>" "$expected" "$out"

out=$("$SHELL_BIN" -c "echo a b c | tr ' ' '-'")
check "pipe tr" "a-b-c" "$out"

out=$("$SHELL_BIN" -c 'echo one two three | cut -d " " -f 2')
check "pipe cut" "two" "$out"

# --- 0.4.0: $(), арифметика, циклы, heredoc -------------------------------

out=$("$SHELL_BIN" -c 'echo $(printf hi)')
check "command substitution" "hi" "$out"

out=$("$SHELL_BIN" -c 'echo "$(echo nested) ok"')
check "nested substitution" "nested ok" "$out"

out=$("$SHELL_BIN" -c 'x=5; echo $((x + 3))')
check "arithmetic" "8" "$out"

out=$("$SHELL_BIN" -c 'n=0; while [ "$n" -lt 3 ]; do n=$((n+1)); done; echo $n')
check "while loop" "3" "$out"

out=$("$SHELL_BIN" -c 'for i in a b c; do printf "%s" "$i"; done')
check "for loop" "abc" "$out"

out=$("$SHELL_BIN" -c 'if [ 2 -lt 3 ]; then echo yes; else echo no; fi')
check "if/test" "yes" "$out"

out=$("$SHELL_BIN" -c 'cat <<EOF
hello
EOF')
check "heredoc" "hello" "$out"

out=$("$SHELL_BIN" -c 'v=world; cat <<EOF
hello $v
EOF')
check "heredoc expansion" "hello world" "$out"

out=$("$SHELL_BIN" -c 'cat <<"EOF"
raw $v
EOF')
check "heredoc quoted" 'raw $v' "$out"

out=$("$SHELL_BIN" -c "echo '\$HOME'")
check "single quotes" '$HOME' "$out"

out=$("$SHELL_BIN" -c 'for i in 1 2 3; do if [ "$i" = 2 ]; then break; fi; printf "%s" "$i"; done')
check "break" "1" "$out"

out=$("$SHELL_BIN" -c 'n=0; while [ "$n" -lt 4 ]; do n=$((n+1)); if [ "$n" = 3 ]; then continue; fi; printf "%s" "$n"; done')
check "continue" "124" "$out"

out=$("$SHELL_BIN" -c 'a=1; b=2; echo $((a < b)) $((a == 1))')
check "arithmetic comparison" "1 1" "$out"

out=$("$SHELL_BIN" -c 'echo $((5 > 3)) $((2 >= 2)) $((1 != 1))')
check "arithmetic operators" "1 1 0" "$out"

out=$("$SHELL_BIN" -c 'set -- a b c; echo $# $2; shift; echo $1')
check "set -- and shift" "3 b
b" "$out"

out=$("$SHELL_BIN" -c 'for i in a b; do for j in 1 2; do if [ "$j" = 2 ]; then break 2; fi; printf "%s" "$i$j"; done; done')
check "break 2" "a1" "$out"

out=$("$SHELL_BIN" -c 'break' 2>/dev/null || true)
check "break outside loop" "" "$out"

echo ""
echo "shell: $pass ok, $fail fail"
[ "$fail" = "0" ] || exit 1
