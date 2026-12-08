#include "executor.h"
#include "comm.h"
#include "jobs.h"
#include "redir.h"
#include "signals.h"
#include <signal.h>
#include <errno.h>
#include <limits.h>
#include <strings.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int print_errno(const char *name)
{
    fprintf(stderr, "mysh: %s: %s\n", name, strerror(errno));
    return 1;
}

/* Ищет команду без '/' в PATH
 При успехе не возвращается, при ошибке возвращает -1 и задаёт errno*/
static int exec_from_path(char *const argv[])
{
    if (argv[0][0] == '\0') {
        errno = ENOENT;
        return -1;
    }

    const char *path = getenv("PATH");
    if (path == NULL) {
        path = "/bin:/usr/bin";
    }

    size_t name_length = strlen(argv[0]);
    int search_error = ENOENT;
    const char *directory = path;

    while (directory != NULL) {
        const char *separator = strchr(directory, ':');
        size_t directory_length = separator == NULL
            ? strlen(directory)
            : (size_t)(separator - directory);

        // Проверяем размер до сложения: каталог, имя, '/' и '\0'
        if (name_length > SIZE_MAX - 2 ||
            directory_length > SIZE_MAX - name_length - 2) {
            errno = ENAMETOOLONG;
            return -1;
        }

        // Пустой элемент PATH означает текущий каталог
        size_t prefix_length = directory_length == 0
            ? 0 : directory_length + 1;

        char *candidate = malloc(prefix_length + name_length + 1);
        if (candidate == NULL) {
            return -1;
        }

        if (directory_length != 0) {
            memcpy(candidate, directory, directory_length);
            candidate[directory_length] = '/';
        }
        memcpy(candidate + prefix_length,
               argv[0], name_length + 1);

        execv(candidate, argv);

        int exec_error = errno;
        free(candidate);

        if (exec_error == EACCES) {
            search_error = EACCES;
        }

        if (exec_error != ENOENT &&
            exec_error != ENOTDIR &&
            exec_error != EACCES) {
            errno = exec_error;
            return -1;
        }

        directory = separator == NULL ? NULL : separator + 1;
    }

    errno = search_error;
    return -1;
}

// выводит таблицу заданий
static int builtin_jobs(const ast_simple_t *command)
{
    if (command->argc != 1) {
        fputs("mysh: jobs: arguments are not supported\n", stderr);
        return 2;
    }
    return jobs_print_list();
}

// без аргументов ждёт все задания, иначе указанные
static int builtin_wait(const ast_simple_t *command)
{
    if (command->argc == 1) {
        return jobs_wait_all();
    }
    int status = 0;
    for (size_t i = 1; i < command->argc; ++i) {
        status = jobs_wait_target(command->argv[i]);
    }
    return status;
}

// убирает задание из таблицы, процессы продолжают работать
static int builtin_disown(const ast_simple_t *command)
{
    if (command->argc > 2) {
        fputs("mysh: disown: too many arguments\n", stderr);
        return 1;
    }
    const char *spec = command->argc == 2 ? command->argv[1] : NULL;
    int id = jobs_resolve(spec);
    if (id < 0) {
        fprintf(stderr, "mysh: disown: %s: no such job\n",
                spec != NULL ? spec : "current");
        return 1;
    }
    jobs_remove(id);
    return 0;
}

// переводит остановленное или фоновое задание на передний план
static int builtin_fg(const ast_simple_t *command, shell_state_t *state)
{
    if (!state->interactive) {
        fputs("mysh: fg: no job control\n", stderr);
        return 1;
    }
    if (command->argc > 2) {
        fputs("mysh: fg: too many arguments\n", stderr);
        return 1;
    }

    jobs_poll();
    const char *spec = command->argc == 2 ? command->argv[1] : NULL;
    int id = jobs_resolve(spec);
    if (id < 0) {
        fprintf(stderr, "mysh: fg: %s: no such job\n",
                spec != NULL ? spec : "current");
        return 1;
    }

    pid_t pgid = jobs_get_pgid(id);
    if (dprintf(STDOUT_FILENO, "%s\n", jobs_get_command(id)) < 0) {
        perror("mysh: fg");
        return 1;
    }

    if (signals_set_terminal_pgrp(pgid) != 0) {
        return 1;
    }
    if (kill(-pgid, SIGCONT) == -1) {
        print_errno("kill");
        signals_set_terminal_pgrp(state->shell_pgid);
        return 1;
    }

    jobs_mark_running(id);
    int status = jobs_wait_foreground(id);
    if (signals_set_terminal_pgrp(state->shell_pgid) != 0 && status == 0) {
        status = 1;
    }
    return status;
}

// возобновляет остановленное задание в фоне
static int builtin_bg(const ast_simple_t *command, const shell_state_t *state)
{
    if (!state->interactive) {
        fputs("mysh: bg: no job control\n", stderr);
        return 1;
    }
    if (command->argc > 2) {
        fputs("mysh: bg: too many arguments\n", stderr);
        return 1;
    }

    jobs_poll();
    const char *spec = command->argc == 2 ? command->argv[1] : NULL;
    int id = jobs_resolve(spec);
    if (id < 0) {
        fprintf(stderr, "mysh: bg: %s: no such job\n",
                spec != NULL ? spec : "current");
        return 1;
    }

    job_state_t job_state = jobs_get_state(id);
    if (job_state == JOB_RUNNING) {
        fprintf(stderr, "mysh: bg: job %d already in background\n", id);
        return 0;
    }
    if (job_state == JOB_DONE) {
        fprintf(stderr, "mysh: bg: job %d has terminated\n", id);
        jobs_remove(id);
        return 1;
    }

    pid_t pgid = jobs_get_pgid(id);
    if (kill(-pgid, SIGCONT) == -1) {
        return print_errno("kill");
    }

    jobs_mark_running(id);
    if (dprintf(STDOUT_FILENO, "[%d]+ %s &\n", id, jobs_get_command(id)) < 0) {
        perror("mysh: bg");
        return 1;
    }
    return 0;
}

// переводит имя ("TERM", "SIGTERM") или номер сигнала в номер, иначе -1
static int parse_signal(const char *spec)
{
    static const struct {
        const char *name;
        int sig;
    } table[] = {
        {"HUP", SIGHUP},   {"INT", SIGINT},   {"QUIT", SIGQUIT},
        {"KILL", SIGKILL}, {"TERM", SIGTERM}, {"STOP", SIGSTOP},
        {"CONT", SIGCONT}, {"TSTP", SIGTSTP}, {"TTIN", SIGTTIN},
        {"TTOU", SIGTTOU}, {"USR1", SIGUSR1}, {"USR2", SIGUSR2},
        {"CHLD", SIGCHLD}, {"ALRM", SIGALRM}, {"PIPE", SIGPIPE}
    };

    if (spec == NULL || spec[0] == '\0') {
        return -1;
    }

    if ((unsigned char)spec[0] >= '0' && (unsigned char)spec[0] <= '9') {
        char *end = NULL;
        errno = 0;
        long val = strtol(spec, &end, 10);
        /* 0 — проверка существования процесса, 1..64 — стандартные и RT-сигналы */
        enum { MAX_SIGNAL_NUM = 64 };
        if (*end != '\0' || errno == ERANGE || val < 0 || val > MAX_SIGNAL_NUM) {
            return -1;
        }
        return (int)val;
    }

    const size_t sig_prefix_len = sizeof("SIG") - 1;
    if (strncasecmp(spec, "SIG", sig_prefix_len) == 0) {
        spec += sig_prefix_len;
    }
    if (spec[0] == '\0') {
        return -1;
    }

    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
        if (strcasecmp(spec, table[i].name) == 0) {
            return table[i].sig;
        }
    }
    return -1;
}

// посылает сигнал процессу (PID) или заданию (%n / %+ / %-)
static int builtin_kill(const ast_simple_t *command)
{
    if (command->argc < 2) {
        fputs("mysh: kill: usage: kill [-s sigspec | -sigspec] pid | %job ...\n", stderr);
        return 1;
    }

    int sig = SIGTERM;
    size_t first_target = 1;

    if (strcmp(command->argv[1], "-s") == 0) {
        if (command->argc < 3) {
            fputs("mysh: kill: -s: option requires an argument\n", stderr);
            return 1;
        }
        sig = parse_signal(command->argv[2]);
        if (sig < 0) {
            fprintf(stderr, "mysh: kill: %s: invalid signal specification\n",
                    command->argv[2]);
            return 1;
        }
        first_target = 3;
    } else if (command->argv[1][0] == '-') {
        const char *sig_spec = &command->argv[1][1];
        sig = parse_signal(sig_spec);
        if (sig < 0) {
            fprintf(stderr, "mysh: kill: %s: invalid signal specification\n",
                    sig_spec);
            return 1;
        }
        first_target = 2;
    }

    if (first_target >= command->argc) {
        fputs("mysh: kill: usage: kill [-s sigspec | -sigspec] pid | %job ...\n", stderr);
        return 1;
    }

    jobs_poll();
    int exit_code = 0;

    for (size_t i = first_target; i < command->argc; ++i) {
        const char *target = command->argv[i];
        if (target[0] == '%') {
            int id = jobs_resolve(target);
            if (id < 0) {
                fprintf(stderr, "mysh: kill: %s: no such job\n", target);
                exit_code = 1;
                continue;
            }
            if (jobs_send_signal(id, sig) == -1) {
                fprintf(stderr, "mysh: kill: %s: %s\n", target, strerror(errno));
                exit_code = 1;
            }
            continue;
        }

        char *end = NULL;
        errno = 0;
        long long val = strtoll(target, &end, 10);
        if (target[0] == '\0' || *end != '\0' || errno == ERANGE ||
            val <= 0 || val > INT_MAX) {
            fprintf(stderr, "mysh: kill: %s: arguments must be process or job IDs\n",
                    target);
            exit_code = 1;
            continue;
        }

        if (kill((pid_t)val, sig) == -1) {
            fprintf(stderr, "mysh: kill: (%lld): %s\n", val, strerror(errno));
            exit_code = 1;
        }
    }

    return exit_code;
}

typedef int (*builtin_fn)(const ast_simple_t *);

// проверка на встроенную команду (кроме exit)
static builtin_fn find_builtin(const char *name)
{
    if (strcmp(name, "cd") == 0) {
        return comm_cd;
    }
    if (strcmp(name, "pwd") == 0) {
        return comm_pwd;
    }
    if (strcmp(name, "echo") == 0) {
        return comm_echo;
    }
    if (strcmp(name, "help") == 0) {
        return comm_help;
    }
    if (strcmp(name, "umask") == 0) {
        return comm_umask;
    }
    if (strcmp(name, "jobs") == 0) {
        return builtin_jobs;
    }
    if (strcmp(name, "wait") == 0) {
        return builtin_wait;
    }
    if (strcmp(name, "disown") == 0) {
        return builtin_disown;
    }
        if (strcmp(name, "kill") == 0) {
        return builtin_kill;
    }
    return NULL;
}

static bool is_builtin_command(const char *name)
{
    return find_builtin(name) != NULL ||
           strcmp(name, "exit") == 0 ||
           strcmp(name, "exec") == 0 ||
           strcmp(name, "fg") == 0 ||
           strcmp(name, "bg") == 0;
}

static int call_builtin(const ast_simple_t *command, shell_state_t *state)
{
    if (strcmp(command->argv[0], "exit") == 0) {
        return comm_exit(command, state->last_status, &state->should_exit);
    }
    if (strcmp(command->argv[0], "fg") == 0) {
        return builtin_fg(command, state);
    }
    if (strcmp(command->argv[0], "bg") == 0) {
        return builtin_bg(command, state);
    }
    return find_builtin(command->argv[0])(command);
}

static int run_builtin_in_parent(const ast_node_t *node, shell_state_t *state)
{
    if (node->redirection_count == 0) {
        return call_builtin(node->data.simple, state);
    }

    int saved[3];
    if (redir_save_std(node, saved) != 0) {
        return 1;
    }

    int status = redir_apply(node);
    if (status == 0) {
        status = call_builtin(node->data.simple, state);
    }
    if (redir_restore_std(saved) != 0) {
        status = 1;
    }
    return status;
}

static int run_node(const ast_node_t *node, shell_state_t *state);

static void exec_external(char *const argv[])
{
    if (strchr(argv[0], '/') != NULL) {
        execv(argv[0], argv);
    } else {
        exec_from_path(argv);
    }
}

// встроенная exec: перенаправляет потоки самого шелла или заменяет его программой
static int run_exec(const ast_node_t *node, shell_state_t *state)
{
    if (redir_apply(node) != 0) {
        return 1;
    }

    const ast_simple_t *command = node->data.simple;
    if (command->argc == 1) {
        return 0;
    }

    if (state->interactive && signals_restore_child() != 0) {
        signals_init_interactive(&state->shell_pgid);
        return 1;
    }

    char *const *exec_argv = &command->argv[1];
    exec_external(exec_argv);

    int code = (errno == ENOENT || errno == ENOTDIR) ? 127 : 126;
    print_errno(exec_argv[0]);
    if (state->interactive) {
        signals_init_interactive(&state->shell_pgid);
    } else {
        state->should_exit = true;
    }
    return code;
}

// настраивает потоки команды (и |& при необходимости), затем запускает её
static void run_child_stage(const ast_node_t *node, bool pipe_stderr, const shell_state_t *state)
{
    if (redir_apply(node) != 0) {
        _exit(1);
    }// для |& гоним ошибки туда же, куда уже направлен обычный вывод
    if (pipe_stderr && redir_dup2(STDOUT_FILENO, STDERR_FILENO) != 0) {
        _exit(1);
    }
    if (node->type == AST_SUBSHELL) {
        jobs_free_all();
        shell_state_t child_state = *state;
        child_state.should_exit = false;
        child_state.interactive = false;
        _exit(run_node(node->data.child, &child_state));
    }

    const ast_simple_t *command = node->data.simple;
    char *const *exec_argv = command->argv;
    if (strcmp(command->argv[0], "exec") == 0) {
        if (command->argc == 1) {
            _exit(0);
        }
        exec_argv = &command->argv[1];
    } else if (is_builtin_command(command->argv[0])) {
        shell_state_t child_state = *state;
        child_state.interactive = false;
        _exit(call_builtin(command, &child_state));
    }

    exec_external(exec_argv);

    int code = (errno == ENOENT || errno == ENOTDIR) ? 127 : 126;
    print_errno(exec_argv[0]);
    _exit(code);
}

static int wait_pipeline(size_t count, size_t started, const pid_t *pids)
{
    size_t remaining = started;
    int last_status = 0;

    while (remaining > 0) {
        int status;
        pid_t pid = waitpid(-1, &status, 0);
        if (pid == -1 && errno == EINTR) {
            continue;
        }
        if (pid == -1) {
            return print_errno("waitpid");
        }
        jobs_update_process(pid, status);

        for (size_t i = 0; i < started; ++i) {
            if (pids[i] != pid) {
                continue;
            }
            --remaining;
            if (i + 1 == count) {
                if (WIFEXITED(status)) {
                    last_status = WEXITSTATUS(status);
                } else if (WIFSIGNALED(status)) {
                    last_status = 128 + WTERMSIG(status);
                } else {
                    last_status = 1;
                }
            }
            break;
        }
    }

    return last_status;
}

// запуск конвейера
static int run_pipeline(const ast_node_t *node, bool background, const shell_state_t *state)
{
    const ast_node_t *job_node = node;
    // дерево | в массив
    size_t count = 1;
    for (const ast_node_t *p = node; p->type == AST_PIPE; p = p->data.binary.left) {
        ++count;
    }

    const ast_node_t **stages = calloc(count, sizeof(*stages));
    bool *pipe_errs = calloc(count, sizeof(*pipe_errs));
    pid_t *pids = calloc(count, sizeof(*pids));
    if (stages == NULL || pipe_errs == NULL || pids == NULL) {
        free(stages);
        free(pipe_errs);
        free(pids);
        return print_errno("calloc");
    }

    for (size_t i = count - 1; i > 0; --i) {
        stages[i] = node->data.binary.right;
        pipe_errs[i - 1] = node->data.binary.pipe_stderr;
        node = node->data.binary.left;
    }
    stages[0] = node;

    sigset_t old_mask;
    if (signals_block_chld(&old_mask) != 0) { // блок SIGCHLD
        free(stages);
        free(pipe_errs);
        free(pids);
        return 1;
    }

    size_t started = 0;
    pid_t pgid = 0;
    int prev_read = -1;
    int result = 0;

    for (size_t i = 0; i < count; ++i) {
        int pipe_fds[2] = {-1, -1};
        if (i + 1 < count && pipe(pipe_fds) == -1) {
            result = print_errno("pipe");
            break;
        }

        pid_t pid = fork();
        if (pid == 0) {
            if (state->interactive) {
                pid_t target_pgid = pgid == 0 ? getpid() : pgid;
                if (setpgid(0, target_pgid) == -1 && errno != EACCES) {
                    _exit(print_errno("setpgid"));
                }
                if (!background && signals_set_terminal_pgrp(target_pgid) != 0) {
                    _exit(1);
                }
            }
            if (signals_restore_child() != 0 || signals_restore_mask(&old_mask) != 0) {
                _exit(1);
            }
            //ребенок закрывает конец чтения нового потока
            if (pipe_fds[0] != -1 && close(pipe_fds[0]) == -1) {
                _exit(print_errno("close"));
            }
            // prev_read на вход
            if (prev_read != -1) {
                if (redir_dup2(prev_read, STDIN_FILENO) != 0) {
                    _exit(1);
                }
                if (close(prev_read) == -1) {
                    _exit(print_errno("close"));
                }
            }
            // pipe_fds на выход
            if (pipe_fds[1] != -1) {
                if (redir_dup2(pipe_fds[1], STDOUT_FILENO) != 0) {
                    _exit(1);
                }
                if (close(pipe_fds[1]) == -1) {
                    _exit(print_errno("close"));
                }
            }
            run_child_stage(stages[i], pipe_errs[i], state);
        }

        if (pid == -1) {
            result = print_errno("fork");
        } else {
            if (pgid == 0) {
                pgid = pid;
            }
            if (state->interactive) {
                if (setpgid(pid, pgid) == -1 && errno != EACCES) {
                    print_errno("setpgid");
                }
                if (i == 0 && !background) {
                    signals_set_terminal_pgrp(pgid);
                }
            }
            pids[started++] = pid;
        }

        // родитель закрывает остатки
        if (prev_read != -1 && close(prev_read) == -1) {
            result = print_errno("close");
        }
        if (pipe_fds[1] != -1 && close(pipe_fds[1]) == -1) {
            result = print_errno("close");
        }
        prev_read = pipe_fds[0];

        if (result != 0) {
            break;
        }
    }

    if (prev_read != -1 && close(prev_read) == -1) {
        result = print_errno("close");
    }

    if (result != 0) {
        for (size_t i = 0; i < started; ++i) {
            if (kill(pids[i], SIGKILL) == -1 && errno != ESRCH) {
                print_errno("kill");
            }
        }
        wait_pipeline(count, started, pids);
        if (state->interactive && !background) {
            signals_set_terminal_pgrp(state->shell_pgid);
        }
    } else if (background) {
        pid_t job_pgid = state->interactive ? pgid : 0;
        int job_id = jobs_add(job_pgid, pids, started, job_node, JOB_RUNNING);
        if (job_id < 0) {
            fputs("mysh: jobs: out of memory\n", stderr);
            result = 1;
        } else if (state->interactive) {
            dprintf(STDERR_FILENO, "[%d] %lld\n", job_id, (long long)pgid);
        }
    } else if (state->interactive) {
        int job_id = jobs_add(pgid, pids, started, job_node, JOB_RUNNING);
        if (job_id > 0) {
            result = jobs_wait_foreground(job_id);
        } else {
            result = wait_pipeline(count, started, pids);
        }
        if (signals_set_terminal_pgrp(state->shell_pgid) != 0 && result == 0) {
            result = 1;
        }
    } else {
        result = wait_pipeline(count, started, pids);
    }

    if (signals_restore_mask(&old_mask) != 0) {
        result = 1;
    }
    free(stages);
    free(pipe_errs);
    free(pids);
    return result;
}

// проверка узлов на работу с exec
static bool is_supported(const ast_node_t *node)
{
    switch (node->type) {
    case AST_SIMPLE:
        return true;
    case AST_PIPE: 
    case AST_SEQUENCE: 
    case AST_AND:
    case AST_OR:
        return is_supported(node->data.binary.left) &&
               is_supported(node->data.binary.right);
    case AST_BACKGROUND:
    case AST_SUBSHELL:
        return is_supported(node->data.child);
    }
    return false;
}

// запуск фонового элемента (&): конвейеры через run_pipeline, остальное через fork
static int run_background(const ast_node_t *node, const shell_state_t *state)
{
    if (node->type == AST_SIMPLE || node->type == AST_PIPE ||
        node->type == AST_SUBSHELL) {
        return run_pipeline(node, true, state);
    }

    sigset_t old_mask;
    if (signals_block_chld(&old_mask) != 0) {
        return 1;
    }

    pid_t pid = fork();
    if (pid == -1) {
        int err = print_errno("fork");
        signals_restore_mask(&old_mask);
        return err;
    }
    if (pid == 0) {
        if (state->interactive && setpgid(0, getpid()) == -1 && errno != EACCES) {
            _exit(print_errno("setpgid"));
        }
        if (signals_restore_child() != 0 || signals_restore_mask(&old_mask) != 0) {
            _exit(1);
        }
        jobs_free_all();
        shell_state_t child_state = *state;
        child_state.should_exit = false;
        child_state.interactive = false;
        _exit(run_node(node, &child_state));
    }

    if (state->interactive && setpgid(pid, pid) == -1 && errno != EACCES) {
        print_errno("setpgid");
    }

    int status = 0;
    pid_t job_pgid = state->interactive ? pid : 0;
    int job_id = jobs_add(job_pgid, &pid, 1, node, JOB_RUNNING);
    if (job_id < 0) {
        fputs("mysh: jobs: out of memory\n", stderr);
        status = 1;
    } else if (state->interactive) {
        dprintf(STDERR_FILENO, "[%d] %lld\n", job_id, (long long)pid);
    }

    if (signals_restore_mask(&old_mask) != 0) {
        status = 1;
    }
    return status;
}

// выполнение узла AST: списки, условия &&/||, фон &, встроенные и конвейеры
static int run_node(const ast_node_t *node, shell_state_t *state)
{
    int status = 0;

    switch (node->type) {
    case AST_SEQUENCE:
        status = run_node(node->data.binary.left, state);
        if (!state->should_exit) {
            status = run_node(node->data.binary.right, state);
        }
        break;
    case AST_AND:
        status = run_node(node->data.binary.left, state);
        if (!state->should_exit && status == 0) {
            status = run_node(node->data.binary.right, state);
        }
        break;
    case AST_OR:
        status = run_node(node->data.binary.left, state);
        if (!state->should_exit && status != 0) {
            status = run_node(node->data.binary.right, state);
        }
        break;
    case AST_BACKGROUND:
        status = run_background(node->data.child, state);
        break;
    case AST_SIMPLE:
        if (strcmp(node->data.simple->argv[0], "exec") == 0) {
            status = run_exec(node, state);
        } else if (is_builtin_command(node->data.simple->argv[0])) {
            status = run_builtin_in_parent(node, state);
        } else {
            status = run_pipeline(node, false, state);
        }
        break;
    case AST_PIPE:
    case AST_SUBSHELL:
        status = run_pipeline(node, false, state);
        break;
    default:
        status = 2;
        break;
    }

    state->last_status = status;
    return status;
}

int executor_run(const ast_node_t *node, shell_state_t *state)
{
    if (signals_consume_sigchld()) {
        jobs_poll();
    }
    if (node == NULL) {
        return state->last_status;
    }
    if (!is_supported(node)) {
        fputs("mysh: executor: unsupported command syntax\n", stderr);
        state->last_status = 2;
        return 2;
    }
    return run_node(node, state);
}