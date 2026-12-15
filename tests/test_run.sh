#!/bin/bash
# Выполняет одни и те же команды в mysh и bash, сравнивает вывод и код возврата.
set -u

program=$(realpath "${1:-./mysh}")
tmpdir=$(mktemp -d "${TMPDIR:-/tmp}/mysh-run.XXXXXX")
trap 'rm -rf "$tmpdir"' EXIT
failed=0

# $1 - команда, $2 - как запускать: через -c или через стандартный ввод
run_one() {
    for shell in bash "$program"; do
        rm -rf "$tmpdir/work"
        mkdir "$tmpdir/work"
        name=$(basename "$shell")
        if [ "$2" = "-c" ]; then
            (cd "$tmpdir/work" && timeout 10 "$shell" -c "$1" \
                >"$tmpdir/$name.out" </dev/null) 2>/dev/null
        else
            (cd "$tmpdir/work" && printf '%s\n' "$1" | timeout 10 "$shell" \
                >"$tmpdir/$name.out") 2>/dev/null
        fi
        echo "exit code: $?" >>"$tmpdir/$name.out"
    done
    if ! diff -u "$tmpdir/bash.out" "$tmpdir/$(basename "$program").out"; then
        printf 'FAILED (%s): %s\n' "$2" "$1" >&2
        failed=1
    fi
}

check() {
    run_one "$1" -c
    run_one "$1" stdin
}

# коды возврата
check 'true'
check 'false'
check 'no_such_command'
check '/etc/passwd'
check '/no/such/file'
check "sh -c 'exit 42'"
check "sh -c 'kill -9 \$\$'"
check 'exit 300'
check 'false; exit'

# кавычки
check "echo \"a b\" 'c  d' e\\ f \"\" x\"y\"z"

# перенаправления
check 'echo one > f; echo two >> f; cat < f'
check 'cat < missing'
check 'echo hi > /no/such/file'
check 'ls missing f &> log; wc -l < log'
check 'echo a > f; echo b &>> f; cat f'
check '> f echo hi; cat f'
check 'echo data > f; cat <> f'
check 'pwd > f; cd /; pwd'

# конвейеры
check 'echo hello | cat | tr a-z A-Z'
check 'yes | head -n 3'
check 'false | true'
check 'true | false'
check 'ls missing |& wc -l'
check 'cd / | true; pwd | wc -l'
check 'seq 100000 | sort -n | tail -n 1'

# списки и подоболочки
check 'true && echo yes || echo no'
check 'false && echo yes || echo no'
check 'false || true && echo both'
check '(cd /; pwd); (exit 5)'
check '(echo a; echo b) | sort -r'
check '(echo a; (echo b)) > f; cat f'

# фон и wait
check "sh -c 'exit 7' & wait %1"
check 'sleep 0.1 & wait; echo done'
check 'sleep 5 & kill %1; wait %1'
check 'fg'

# встроенные команды
check 'echo -n abc'
check 'cd /no/such/dir'
check 'umask 027; umask'
check 'umask 999'
check 'exec echo replaced; echo never'
check 'exec no_such_command; echo never'

# ввод из нескольких строк и ошибки синтаксиса
check 'echo a |
cat &&
echo b'
check '(echo a
echo b)'
check 'echo first
)
echo second'
check 'echo first
echo "not closed'
check '# только комментарий'

if [ "$failed" -ne 0 ]; then
    exit 1
fi
echo 'run tests passed'
