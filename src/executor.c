#include "executor.h"
#include "comm.h"
#include "redir.h"
#include "signals.h"
#include <signal.h>
#include <errno.h>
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
static int exec_from_path(const ast_simple_t *command)
{
    if (command->argv[0][0] == '\0') {
        errno = ENOENT;
        return -1;
    }

    const char *path = getenv("PATH");
    if (path == NULL) {
        path = "/bin:/usr/bin";
    }

    size_t name_length = strlen(command->argv[0]);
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
               command->argv[0], name_length + 1);

        execv(candidate, command->argv);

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
    return NULL;
}

static bool is_builtin_command(const char *name)
{
    return find_builtin(name) != NULL || strcmp(name, "exit") == 0;
}

static int call_builtin(const ast_simple_t *command, shell_state_t *state)
{
    if (strcmp(command->argv[0], "exit") == 0) {
        return comm_exit(command, state->last_status, &state->should_exit);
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
        shell_state_t child_state = *state;
        child_state.should_exit = false;
        _exit(run_node(node->data.child, &child_state));
    }

    const ast_simple_t *command = node->data.simple;
    if (is_builtin_command(command->argv[0])) {
        shell_state_t child_state = *state;
        _exit(call_builtin(command, &child_state));
    }

    if (strchr(command->argv[0], '/') != NULL) {
        execv(command->argv[0], command->argv);
    } else {
        exec_from_path(command);
    }

    int code = (errno == ENOENT || errno == ENOTDIR) ? 127 : 126;
    print_errno(command->argv[0]);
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
            if (signals_restore_mask(&old_mask) != 0) {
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
    }

    if (!background || result != 0) {
        int wait_res = wait_pipeline(count, started, pids);
        if (result == 0) {
            result = wait_res;
        }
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
// запуск фонового элемента (&): конвейеры через run_pipeline, остальное через fork
static int run_background(const ast_node_t *node, const shell_state_t *state)
{
    if (node->type == AST_SIMPLE || node->type == AST_PIPE ||
        node->type == AST_SUBSHELL) {
        return run_pipeline(node, true, state);
    }

    pid_t pid = fork();
    if (pid == -1) {
        return print_errno("fork");
    }
    if (pid == 0) {
        shell_state_t child_state = *state;
        child_state.should_exit = false;
        _exit(run_node(node, &child_state));
    }
    return 0;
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
        if (is_builtin_command(node->data.simple->argv[0])) {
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
    if (node == NULL) {
        return state->last_status;
    }
    if (!is_supported(node)) {
        fputs("mysh: executor: unsupported command syntax\n", stderr);
        state->last_status = 2;
        return 2;
    }
    if (signals_init_background() != 0) {
        state->last_status = 1;
        return 1;
    }
    return run_node(node, state);
}