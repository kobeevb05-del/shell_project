#include "jobcmd.h"
#include "comm.h"
#include "jobs.h"
#include "signals.h"
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include <unistd.h>

static int print_errno(const char *name)
{
    fprintf(stderr, "mysh: %s: %s\n", name, strerror(errno));
    return 1;
}

// выводит таблицу заданий
int jobcmd_jobs(const ast_simple_t *command)
{
    if (command->argc != 1) {
        fputs("mysh: jobs: arguments are not supported\n", stderr);
        return 2;
    }
    return jobs_print_list();
}

// без аргументов ждёт все задания, иначе указанные
int jobcmd_wait(const ast_simple_t *command)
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
int jobcmd_disown(const ast_simple_t *command)
{
    if (command->argc > 2) {
        fputs("mysh: disown: too many arguments\n", stderr);
        return 1;
    }
    const char *spec = command->argc == 2 ? command->argv[1] : NULL;
    int id = jobs_resolve(spec);
    if (id < 0) {
        fprintf(stderr, "mysh: disown: %s: no such job\n", spec != NULL ? spec : "current");
        return 1;
    }
    jobs_remove(id);
    return 0;
}

// переводит остановленное или фоновое задание на передний план
int jobcmd_fg(const ast_simple_t *command, shell_state_t *state)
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
        fprintf(stderr, "mysh: fg: %s: no such job\n", spec != NULL ? spec : "current");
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
int jobcmd_bg(const ast_simple_t *command, const shell_state_t *state)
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
        fprintf(stderr, "mysh: bg: %s: no such job\n", spec != NULL ? spec : "current");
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
    } table[] = {{"HUP", SIGHUP},   {"INT", SIGINT},   {"QUIT", SIGQUIT}, {"KILL", SIGKILL},
                 {"TERM", SIGTERM}, {"STOP", SIGSTOP}, {"CONT", SIGCONT}, {"TSTP", SIGTSTP},
                 {"TTIN", SIGTTIN}, {"TTOU", SIGTTOU}, {"USR1", SIGUSR1}, {"USR2", SIGUSR2},
                 {"CHLD", SIGCHLD}, {"ALRM", SIGALRM}, {"PIPE", SIGPIPE}};

    if (spec == NULL || spec[0] == '\0') {
        return -1;
    }

    if ((unsigned char)spec[0] >= '0' && (unsigned char)spec[0] <= '9') {
        char *end = NULL;
        errno = 0;
        long val = strtol(spec, &end, 10);
        /* 0 - проверка существования процесса, 1..64 - стандартные и RT-сигналы */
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
int jobcmd_kill(const ast_simple_t *command)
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
            fprintf(stderr, "mysh: kill: %s: invalid signal specification\n", command->argv[2]);
            return 1;
        }
        first_target = 3;
    } else if (command->argv[1][0] == '-') {
        const char *sig_spec = &command->argv[1][1];
        sig = parse_signal(sig_spec);
        if (sig < 0) {
            fprintf(stderr, "mysh: kill: %s: invalid signal specification\n", sig_spec);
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
        if (target[0] == '\0' || *end != '\0' || errno == ERANGE || val <= 0 || val > INT_MAX) {
            fprintf(stderr, "mysh: kill: %s: arguments must be process or job IDs\n", target);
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

// exit предупреждает об остановленных заданиях
int jobcmd_exit(const ast_simple_t *command, shell_state_t *state)
{
    if (command->argc > 2) {
        state->exit_warned = false;
        fputs("mysh: exit: too many arguments\n", stderr);
        return 1;
    }
    if (state->interactive && !state->exit_warned && jobs_has_stopped()) {
        fputs("There are stopped jobs.\n", stderr);
        state->exit_warned = true;
        return 1;
    }
    state->exit_warned = false;
    return comm_exit(command, state->last_status, &state->should_exit);
}
