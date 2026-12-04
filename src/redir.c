#include "redir.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int redir_error(const char *name)
{
    fprintf(stderr, "mysh: %s: %s\n", name, strerror(errno));
    return 1;
}

// открывает файл (если помешал фоновый сигнал, пробует ещё раз)
static int open_retry(const char *path, int flags)
{
    int fd;
    do {
        fd = open(path, flags, 0666);
    } while (fd == -1 && errno == EINTR);
    return fd;
}

// подмена потока при сигналах (с возвратом номера)
static int dup2_retry(int source, int target)
{
    int result;
    do {
        result = dup2(source, target);
    } while (result == -1 && errno == EINTR);
    return result == -1 ? -1 : 0;
}

// подставляет файл вместо нужного потока и убирает лишний дескриптор
static int redirect_file(const char *path, int target, int flags)
{
    int fd = open_retry(path, flags);
    if (fd == -1) {
        return -1;
    }
    if (fd == target) {
        return 0;
    }

    int result = dup2_retry(fd, target);
    int dup_error = errno;
    int close_result = close(fd);
    if (result == -1) {
        errno = dup_error;
        return -1;
    }
    return close_result;
}

// сливает обычный вывод и ошибки в один общий файл
static int redirect_all(const char *path, int flags)
{
    int fd = open_retry(path, flags);
    if (fd == -1) {
        return -1;
    }

    int result = 0;
    if (fd != STDOUT_FILENO) {
        result = dup2_retry(fd, STDOUT_FILENO);
    }
    if (result == 0 && fd != STDERR_FILENO) {
        result = dup2_retry(fd, STDERR_FILENO);
    }

    int dup_error = errno;
    if (fd != STDOUT_FILENO && fd != STDERR_FILENO) {
        if (close(fd) == -1 && result == 0) {
            return -1;
        }
    }
    if (result == -1) {
        errno = dup_error;
        return -1;
    }
    return 0;
}

// переключ потоков (для пайпов и ошибок)
int redir_dup2(int source, int target)
{
    if (dup2_retry(source, target) == -1) {
        return redir_error("dup2");
    }
    return 0;
}

// применяет все перенаправления команды слева направо
int redir_apply(const ast_node_t *node)
{
    for (size_t i = 0; i < node->redirection_count; ++i) {
        const ast_redirection_t *redir = &node->redirections[i];
        int target = STDOUT_FILENO;
        int flags = O_WRONLY | O_CREAT | O_TRUNC;

        switch (redir->type) {
        case AST_REDIR_IN:
            target = STDIN_FILENO;
            flags = O_RDONLY;
            break;
        case AST_REDIR_OUT:
            break;
        case AST_REDIR_APPEND:
            flags = O_WRONLY | O_CREAT | O_APPEND;
            break;
        case AST_REDIR_RW:
            target = STDIN_FILENO;
            flags = O_RDWR | O_CREAT;
            break;
        case AST_REDIR_ALL:
            if (redirect_all(redir->path, O_WRONLY | O_CREAT | O_TRUNC) != 0) {
                return redir_error(redir->path);
            }
            continue;
        case AST_REDIR_ALL_APP:
            if (redirect_all(redir->path, O_WRONLY | O_CREAT | O_APPEND) != 0) {
                return redir_error(redir->path);
            }
            continue;
        }

        if (redirect_file(redir->path, target, flags) == -1) {
            return redir_error(redir->path);
        }
    }
    return 0;
}

// 1р делает бэкап выбранного потока (если сохранён — пропускает)
static int save_one_fd(int target, int saved[3])
{
    if (saved[target] != -1) {
        return 0;
    }
    do {
        saved[target] = dup(target);
    } while (saved[target] == -1 && errno == EINTR);

    if (saved[target] == -1) {
        redir_error("dup");
        return 1;
    }
    return 0;
}

// делает рез.копию задетых потоков шелла, чтобы своя команда не сломала терминал
int redir_save_std(const ast_node_t *node, int saved[3])
{
    saved[0] = -1;
    saved[1] = -1;
    saved[2] = -1;

    for (size_t i = 0; i < node->redirection_count; ++i) {
        ast_redir_type_t type = node->redirections[i].type;
        if (type == AST_REDIR_IN || type == AST_REDIR_RW) {
            if (save_one_fd(STDIN_FILENO, saved) != 0) goto fail;
        } else if (type == AST_REDIR_ALL || type == AST_REDIR_ALL_APP) {
            if (save_one_fd(STDOUT_FILENO, saved) != 0 ||
                save_one_fd(STDERR_FILENO, saved) != 0) goto fail;
        } else {
            if (save_one_fd(STDOUT_FILENO, saved) != 0) goto fail;
        }
    }
    return 0;

fail:
    for (int k = 0; k < 3; ++k) {
        if (saved[k] != -1) {
            close(saved[k]);
            saved[k] = -1;
        }
    }
    return 1;
}

// возврат прежних потоков после своей команды и выкидывает рез.копии
int redir_restore_std(const int saved[3])
{
    int status = 0;
    for (int fd = 0; fd < 3; ++fd) {
        if (saved[fd] == -1) {
            continue;
        }
        if (redir_dup2(saved[fd], fd) != 0) {
            status = 1;
        }
        if (close(saved[fd]) == -1) {
            status = redir_error("close");
        }
    }
    return status;
}