#include "signals.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t sigint_flag = 0;
static volatile sig_atomic_t sigchld_flag = 0;

static int sig_error(const char *name)
{
    fprintf(stderr, "mysh: %s: %s\n", name, strerror(errno));
    return 1;
}

static void handle_sigint(int sig)
{
    (void)sig;
    sigint_flag = 1;
}

static void handle_sigchld(int sig)
{
    (void)sig;
    sigchld_flag = 1;
}

static int set_signal(int sig, void (*handler)(int), int flags)
{
    struct sigaction action = {0};
    action.sa_handler = handler;
    action.sa_flags = flags;
    if (sigemptyset(&action.sa_mask) == -1 ||
        sigaction(sig, &action, NULL) == -1) {
        return sig_error("sigaction");
    }
    return 0;
}

int signals_init_interactive(pid_t *shell_pgid)
{
    for (;;) {
        pid_t tty_pgid = tcgetpgrp(STDIN_FILENO);
        if (tty_pgid == -1) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        pid_t current_pgid = getpgrp();
        if (tty_pgid == current_pgid) {
            break;
        }
        if (kill(-current_pgid, SIGTTIN) == -1 && errno != ESRCH) {
            return sig_error("kill");
        }
    }

    if (set_signal(SIGQUIT, SIG_IGN, 0) != 0 ||
        set_signal(SIGTSTP, SIG_IGN, 0) != 0 ||
        set_signal(SIGTTIN, SIG_IGN, 0) != 0 ||
        set_signal(SIGTTOU, SIG_IGN, 0) != 0 ||
        set_signal(SIGINT, handle_sigint, 0) != 0 ||
        set_signal(SIGCHLD, handle_sigchld, SA_RESTART) != 0) {
        return 1;
    }

    pid_t pgid = getpid();
    if (getpgrp() != pgid && setpgid(pgid, pgid) == -1) {
        return sig_error("setpgid");
    }
    if (signals_set_terminal_pgrp(pgid) != 0) {
        return 1;
    }
    *shell_pgid = pgid;
    return 0;
}

int signals_init_noninteractive(void)
{
    return set_signal(SIGCHLD, handle_sigchld, SA_RESTART);
}

int signals_restore_child(void)
{
    if (set_signal(SIGINT, SIG_DFL, 0) != 0 ||
        set_signal(SIGQUIT, SIG_DFL, 0) != 0 ||
        set_signal(SIGTSTP, SIG_DFL, 0) != 0 ||
        set_signal(SIGTTIN, SIG_DFL, 0) != 0 ||
        set_signal(SIGTTOU, SIG_DFL, 0) != 0 ||
        set_signal(SIGCHLD, SIG_DFL, 0) != 0) {
        return 1;
    }
    return 0;
}

int signals_set_terminal_pgrp(pid_t pgid)
{
    int res;
    do {
        res = tcsetpgrp(STDIN_FILENO, pgid);
    } while (res == -1 && errno == EINTR);

    if (res == -1 && errno != ENOTTY) {
        return sig_error("tcsetpgrp");
    }
    return 0;
}

int signals_block_chld(sigset_t *old_mask)
{
    sigset_t chld_mask;
    if (sigemptyset(&chld_mask) == -1 ||
        sigaddset(&chld_mask, SIGCHLD) == -1 ||
        sigprocmask(SIG_BLOCK, &chld_mask, old_mask) == -1) {
        return sig_error("sigprocmask");
    }
    return 0;
}

int signals_restore_mask(const sigset_t *old_mask)
{
    if (sigprocmask(SIG_SETMASK, old_mask, NULL) == -1) {
        return sig_error("sigprocmask");
    }
    return 0;
}

bool signals_consume_sigint(void)
{
    if (sigint_flag) {
        sigint_flag = 0;
        return true;
    }
    return false;
}

bool signals_consume_sigchld(void)
{
    if (sigchld_flag) {
        sigchld_flag = 0;
        return true;
    }
    return false;
}