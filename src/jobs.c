#include "jobs.h"
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
    pid_t pid;
    bool exited;
    bool stopped;
    int exit_code;
} job_proc_t; // процесс

typedef struct {
    int id;
    pid_t pgid;
    job_proc_t *procs;
    size_t proc_count;
    job_state_t state;
    int last_status;
    char *command;
    bool notified;
} job_t; // задание

static job_t *jobs = NULL;
static size_t job_count = 0;
static size_t job_capacity = 0;
static int current_id = 0;
static int previous_id = 0;

// печатает ast в текстовый поток
static void format_ast_to_stream(FILE *out, const ast_node_t *node)
{
    if (node == NULL) {
        return;
    }

    switch (node->type) {
    case AST_SIMPLE:
        for (size_t i = 0; i < node->data.simple->argc; ++i) {
            if (i > 0) {
                fputc(' ', out);
            }
            fputs(node->data.simple->argv[i], out);
        }
        break;
    case AST_PIPE:
        format_ast_to_stream(out, node->data.binary.left);
        fputs(node->data.binary.pipe_stderr ? " |& " : " | ", out);
        format_ast_to_stream(out, node->data.binary.right);
        break;
    case AST_AND:
        format_ast_to_stream(out, node->data.binary.left);
        fputs(" && ", out);
        format_ast_to_stream(out, node->data.binary.right);
        break;
    case AST_OR:
        format_ast_to_stream(out, node->data.binary.left);
        fputs(" || ", out);
        format_ast_to_stream(out, node->data.binary.right);
        break;
    case AST_SEQUENCE:
        format_ast_to_stream(out, node->data.binary.left);
        fputs("; ", out);
        format_ast_to_stream(out, node->data.binary.right);
        break;
    case AST_BACKGROUND:
        format_ast_to_stream(out, node->data.child);
        fputs(" &", out);
        break;
    case AST_SUBSHELL:
        fputc('(', out);
        format_ast_to_stream(out, node->data.child);
        fputc(')', out);
        break;
    }

    for (size_t i = 0; i < node->redirection_count; ++i) {
        fprintf(out, " %s %s", ast_redir_symbol(node->redirections[i].type),
                node->redirections[i].path);
    }
}

// собирает строку команды из ast в динамическую память
static char *format_command(const ast_node_t *node)
{
    char *text = NULL;
    size_t size = 0;
    FILE *stream = open_memstream(&text, &size);
    if (stream == NULL) {
        return NULL;
    }
    format_ast_to_stream(stream, node);
    if (fclose(stream) == EOF) {
        free(text);
        return NULL;
    }
    return text != NULL ? text : strdup("");
}

static job_t *find_job(int id)
{
    if (id <= 0) {
        return NULL;
    }
    for (size_t i = 0; i < job_count; ++i) {
        if (jobs[i].id == id) {
            return &jobs[i];
        }
    }
    return NULL;
}

static int pick_fallback_id(int exclude_id)
{
    int best_id = 0;
    for (size_t i = 0; i < job_count; ++i) {
        if (jobs[i].id != exclude_id && jobs[i].state != JOB_DONE) {
            best_id = jobs[i].id;
        }
    }
    return best_id;
}

// двигает текущее (+) и предыдущее (-) задания
static void promote_marker(int id)
{
    if (id <= 0 || id == current_id) {
        return;
    }
    previous_id = current_id;
    current_id = id;
}

// добавляет задание по возрастанию id, через освободившиеся номера
int jobs_add(pid_t pgid, const pid_t *pids, size_t count, const ast_node_t *node, job_state_t state)
{
    if (job_count == job_capacity) {
        if (job_capacity > SIZE_MAX / sizeof(*jobs) / 2) {
            return -1;
        }
        size_t new_cap = job_capacity == 0 ? 8 : job_capacity * 2;
        job_t *new_jobs = realloc(jobs, new_cap * sizeof(*new_jobs));
        if (new_jobs == NULL) {
            return -1;
        }
        jobs = new_jobs;
        job_capacity = new_cap;
    }

    job_proc_t *procs = calloc(count, sizeof(*procs));
    char *cmd = format_command(node);
    if (procs == NULL || cmd == NULL) {
        free(procs);
        free(cmd);
        return -1;
    }

    for (size_t i = 0; i < count; ++i) {
        procs[i].pid = pids[i];
        procs[i].stopped = (state == JOB_STOPPED);
    }

    int id = 1;
    size_t insert_pos = 0;
    while (insert_pos < job_count && jobs[insert_pos].id == id) {
        ++id;
        ++insert_pos;
    }
    for (size_t i = job_count; i > insert_pos; --i) {
        jobs[i] = jobs[i - 1];
    }

    jobs[insert_pos] = (job_t){.id = id,
                               .pgid = pgid,
                               .procs = procs,
                               .proc_count = count,
                               .state = state,
                               .last_status = 0,
                               .command = cmd,
                               .notified = (state == JOB_RUNNING)};
    ++job_count;
    promote_marker(id);
    return id;
}

// разбирает %n, %+, %-, NULL
int jobs_resolve(const char *spec)
{
    if (spec == NULL || spec[0] == '\0' || strcmp(spec, "%+") == 0 || strcmp(spec, "%") == 0) {
        return find_job(current_id) != NULL ? current_id : -1;
    }
    if (strcmp(spec, "%-") == 0) {
        return find_job(previous_id) != NULL ? previous_id : -1;
    }
    if (spec[0] != '%' || spec[1] == '\0') {
        return -1;
    }

    char *end = NULL;
    errno = 0;
    long num = strtol(spec + 1, &end, 10);
    if (*end != '\0' || errno == ERANGE || num <= 0 || num > INT_MAX) {
        return -1;
    }
    return find_job((int)num) != NULL ? (int)num : -1;
}

pid_t jobs_get_pgid(int id)
{
    const job_t *job = find_job(id);
    return job != NULL ? job->pgid : -1;
}

const char *jobs_get_command(int id)
{
    const job_t *job = find_job(id);
    return job != NULL ? job->command : "";
}

job_state_t jobs_get_state(int id)
{
    const job_t *job = find_job(id);
    return job != NULL ? job->state : JOB_DONE;
}

int jobs_get_status(int id)
{
    const job_t *job = find_job(id);
    return job != NULL ? job->last_status : 0;
}

// удаляет задание из таблицы и переназначает + и -
void jobs_remove(int id)
{
    for (size_t i = 0; i < job_count; ++i) {
        if (jobs[i].id != id) {
            continue;
        }
        free(jobs[i].procs);
        free(jobs[i].command);
        for (size_t j = i + 1; j < job_count; ++j) {
            jobs[j - 1] = jobs[j];
        }
        --job_count;

        if (current_id == id) {
            current_id = find_job(previous_id) != NULL ? previous_id : pick_fallback_id(0);
            previous_id = pick_fallback_id(current_id);
        } else if (previous_id == id) {
            previous_id = pick_fallback_id(current_id);
        }
        return;
    }
}

void jobs_free_all(void)
{
    for (size_t i = 0; i < job_count; ++i) {
        free(jobs[i].procs);
        free(jobs[i].command);
    }
    free(jobs);
    jobs = NULL;
    job_count = 0;
    job_capacity = 0;
    current_id = 0;
    previous_id = 0;
}

// достаёт обычный код выхода из числа, которое вернул waitpid
static int decode_wait_status(int status)
{
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    if (WIFSTOPPED(status)) {
        return 128 + WSTOPSIG(status);
    }
    return 1;
}

// собирает общий статус задания по всем его процессам (идёт / на паузе / готово)
static void recompute_job_state(job_t *job)
{
    bool any_running = false;
    bool any_stopped = false;

    for (size_t i = 0; i < job->proc_count; ++i) {
        if (job->procs[i].exited) {
            continue;
        }
        if (job->procs[i].stopped) {
            any_stopped = true;
        } else {
            any_running = true;
        }
    }

    if (any_running) { // хоть один процесс ещё крутится - всё задание в работе
        job->state = JOB_RUNNING;
    } else if (any_stopped) { // живых нет, но есть на паузе - ставим Stopped и даём +
        if (job->state != JOB_STOPPED) {
            job->notified = false;
            promote_marker(job->id);
        }
        job->state = JOB_STOPPED;
    } else { // все вышли - задание готово, запоминаем код последнего в цепочке
        if (job->state != JOB_DONE) {
            job->notified = false;
        }
        job->state = JOB_DONE;
        if (job->proc_count > 0) {
            job->last_status = job->procs[job->proc_count - 1].exit_code;
        }
    }
}

// обновляет статус одного процесса pid после waitpid
bool jobs_update_process(pid_t pid, int wait_status)
{
    for (size_t i = 0; i < job_count; ++i) {
        job_t *job = &jobs[i];
        for (size_t j = 0; j < job->proc_count; ++j) {
            if (job->procs[j].pid != pid) {
                continue;
            }
            if (WIFEXITED(wait_status) || WIFSIGNALED(wait_status)) {
                job->procs[j].exited = true;
                job->procs[j].stopped = false;
                job->procs[j].exit_code = decode_wait_status(wait_status);
            } else if (WIFSTOPPED(wait_status)) {
                job->procs[j].stopped = true;
                job->procs[j].exit_code = decode_wait_status(wait_status);
            } else if (WIFCONTINUED(wait_status)) {
                job->procs[j].stopped = false;
            }
            recompute_job_state(job);
            return true;
        }
    }
    return false;
}

// опрашивает все завершившиеся, остановленные или продолженные процессы без ожидания
void jobs_poll(void)
{
    for (;;) {
        int status;
        pid_t pid = waitpid(-1, &status, WNOHANG | WUNTRACED | WCONTINUED);
        if (pid > 0) {
            jobs_update_process(pid, status);
            continue;
        }
        if (pid == -1 && errno == EINTR) {
            continue;
        }
        break;
    }
}

static char marker_for(int id)
{
    if (id == current_id) {
        return '+';
    }
    if (id == previous_id) {
        return '-';
    }
    return ' ';
}

// переводит статус в слово для печати
static const char *state_name(job_state_t state)
{
    switch (state) {
    case JOB_RUNNING: return "Running";
    case JOB_STOPPED: return "Stopped";
    case JOB_DONE: return "Done";
    }
    return "Unknown";
}

// выводит строчку про задание в формате [1]+ Running в указанный поток
static void print_job_line(int fd, const job_t *job)
{
    const char *suffix = job->state == JOB_RUNNING ? " &" : "";
    dprintf(fd, "[%d]%c  %-24s%s%s\n", job->id, marker_for(job->id), state_name(job->state),
            job->command, suffix);
}

// перед новым приглашением сообщает о сменивших статус и подчищает Done
void jobs_notify(void)
{
    jobs_poll();
    for (size_t i = 0; i < job_count;) {
        if (jobs[i].state != JOB_RUNNING && !jobs[i].notified) {
            print_job_line(STDERR_FILENO, &jobs[i]);
            jobs[i].notified = true;
        }
        if (jobs[i].state == JOB_DONE) {
            jobs_remove(jobs[i].id);
        } else {
            ++i;
        }
    }
}

// выводит весь список заданий для jobs и удаляет уже завершённые
int jobs_print_list(void)
{
    jobs_poll();
    for (size_t i = 0; i < job_count;) {
        print_job_line(STDOUT_FILENO, &jobs[i]);
        jobs[i].notified = true;
        if (jobs[i].state == JOB_DONE) {
            jobs_remove(jobs[i].id);
        } else {
            ++i;
        }
    }
    return 0;
}

// помечает задание как снова работающее при запуске через fg или bg
void jobs_mark_running(int id)
{
    job_t *job = find_job(id);
    if (job == NULL) {
        return;
    }
    for (size_t i = 0; i < job->proc_count; ++i) {
        job->procs[i].stopped = false;
    }
    job->state = JOB_RUNNING;
    job->notified = true;
    promote_marker(id);
}

// посылает сигнал группе задания
int jobs_send_signal(int id, int sig)
{
    const job_t *job = find_job(id);
    if (job == NULL) {
        errno = ESRCH;
        return -1;
    }
    if (job->pgid > 0) {
        return kill(-job->pgid, sig);
    }

    bool sent = false;
    for (size_t i = 0; i < job->proc_count; ++i) {
        if (job->procs[i].exited) {
            continue;
        }
        if (kill(job->procs[i].pid, sig) == 0) {
            sent = true;
        } else if (errno != ESRCH) {
            return -1;
        }
    }
    if (!sent) {
        errno = ESRCH;
        return -1;
    }
    return 0;
}

// проверяет, остались ли остановленные задания
bool jobs_has_stopped(void)
{
    jobs_poll();
    for (size_t i = 0; i < job_count; ++i) {
        if (jobs[i].state == JOB_STOPPED) {
            return true;
        }
    }
    return false;
}

// при выходе из шелл посылает SIGHUP заданиям (остановленным SIGCONT)
void jobs_hangup_all(void)
{
    jobs_poll();
    for (size_t i = 0; i < job_count; ++i) {
        if (jobs[i].state == JOB_DONE) {
            continue;
        }
        if (jobs[i].pgid > 0) {
            if (kill(-jobs[i].pgid, SIGHUP) == -1 && errno != ESRCH) {
                fprintf(stderr, "mysh: kill: %s\n", strerror(errno));
            }
            if (jobs[i].state == JOB_STOPPED && kill(-jobs[i].pgid, SIGCONT) == -1 &&
                errno != ESRCH) {
                fprintf(stderr, "mysh: kill: %s\n", strerror(errno));
            }
            continue;
        }
        for (size_t j = 0; j < jobs[i].proc_count; ++j) {
            if (jobs[i].procs[j].exited) {
                continue;
            }
            if (kill(jobs[i].procs[j].pid, SIGHUP) == -1 && errno != ESRCH) {
                fprintf(stderr, "mysh: kill: %s\n", strerror(errno));
            }
            if (jobs[i].state == JOB_STOPPED && kill(jobs[i].procs[j].pid, SIGCONT) == -1 &&
                errno != ESRCH) {
                fprintf(stderr, "mysh: kill: %s\n", strerror(errno));
            }
        }
    }
}

// ждёт задание на переднем плане
// (если остановили через Ctrl-Z, оставляет в таблице)
int jobs_wait_foreground(int id)
{
    job_t *job = find_job(id);
    if (job == NULL) {
        return 0;
    }

    pid_t pgid = job->pgid;
    while ((job = find_job(id)) != NULL && job->state == JOB_RUNNING) {
        int status;
        pid_t pid = waitpid(-pgid, &status, WUNTRACED);
        if (pid == -1 && errno == EINTR) {
            continue;
        }
        if (pid == -1) {
            if (errno == ECHILD) {
                break;
            }
            fprintf(stderr, "mysh: waitpid: %s\n", strerror(errno));
            jobs_remove(id);
            return 1;
        }
        jobs_update_process(pid, status);
    }

    job = find_job(id);
    if (job == NULL) {
        return 0;
    }
    int code = job->last_status;
    if (job->state == JOB_STOPPED) {
        dprintf(STDERR_FILENO, "\n");
        print_job_line(STDERR_FILENO, job);
        job->notified = true;
        return code;
    }
    if (code == 128 + SIGINT) {
        dprintf(STDERR_FILENO, "\n"); // после ^C приглашение начнётся с новой строки
    }

    jobs_remove(id);
    return code;
}

// ждёт все активные фоновые задания (команда wait без аргументов)
int jobs_wait_all(void)
{
    jobs_poll();
    for (;;) {
        bool has_running = false;
        for (size_t i = 0; i < job_count; ++i) {
            if (jobs[i].state == JOB_RUNNING) {
                has_running = true;
                break;
            }
        }
        if (!has_running) {
            break;
        }

        int status;
        pid_t pid = waitpid(-1, &status, 0);
        if (pid == -1 && errno == EINTR) {
            continue;
        }
        if (pid == -1) {
            if (errno == ECHILD) {
                break;
            }
            fprintf(stderr, "mysh: wait: %s\n", strerror(errno));
            return 1;
        }
        jobs_update_process(pid, status);
    }

    for (size_t i = 0; i < job_count;) {
        if (jobs[i].state == JOB_DONE) {
            jobs_remove(jobs[i].id);
        } else {
            ++i;
        }
    }
    return 0;
}

// ждёт задание по "%..." или процесс по PID (wait с аргументом)
int jobs_wait_target(const char *arg)
{
    jobs_poll();

    if (arg[0] == '%') { // ждём группу по номеру задания
        int id = jobs_resolve(arg);
        if (id < 0) {
            fprintf(stderr, "mysh: wait: %s: no such job\n", arg);
            return 127;
        }
        job_t *job = find_job(id);
        while (job != NULL && job->state == JOB_RUNNING) {
            pid_t wait_for = -job->pgid;
            if (job->pgid <= 0) {
                /* В неинтерактивном режиме у задания нет отдельной группы, ждём по PID */
                wait_for = -1;
                for (size_t i = 0; i < job->proc_count; ++i) {
                    if (!job->procs[i].exited && !job->procs[i].stopped) {
                        wait_for = job->procs[i].pid;
                        break;
                    }
                }
                if (wait_for <= 0) {
                    break;
                }
            }
            int status;
            pid_t pid = waitpid(wait_for, &status, WUNTRACED);
            if (pid == -1 && errno == EINTR) {
                continue;
            }
            if (pid == -1) {
                break;
            }
            jobs_update_process(pid, status);
            job = find_job(id);
        }
        if (job == NULL) {
            return 0;
        }
        int code = job->last_status;
        if (job->state == JOB_DONE) { // паузу оставляем, Done удаляем
            jobs_remove(id);
        }
        return code;
    }

    // иначе это должен быть числовой PID
    char *end = NULL;
    errno = 0;
    long long val = strtoll(arg, &end, 10);
    if (arg[0] == '\0' || *end != '\0' || errno == ERANGE || val <= 0) {
        fprintf(stderr, "mysh: wait: %s: not a pid or valid job spec\n", arg);
        return 2;
    }

    pid_t target_pid = (pid_t)val;
    int last_code = 127;
    for (size_t i = 0; i < job_count; ++i) { // ищем PID в своей таблице
        for (size_t j = 0; j < jobs[i].proc_count; ++j) {
            if (jobs[i].procs[j].pid != target_pid) {
                continue;
            }
            int job_id = jobs[i].id;
            while (!jobs[i].procs[j].exited && !jobs[i].procs[j].stopped) {
                int status;
                pid_t got = waitpid(target_pid, &status, WUNTRACED);
                if (got == -1 && errno == EINTR) {
                    continue;
                }
                if (got == -1) {
                    break;
                }
                jobs_update_process(got, status);
                job_t *cur = find_job(job_id); // обновляем индекс на случай сдвига
                if (cur == NULL) {
                    return last_code;
                }
                i = (size_t)(cur - jobs);
            }
            last_code = jobs[i].procs[j].exit_code;
            if (jobs[i].state == JOB_DONE) {
                jobs_remove(job_id);
            }
            return last_code;
        }
    }

    for (;;) { // если target_pid не нашёлся в таблице jobs
        int status;
        pid_t got = waitpid(target_pid, &status, 0);
        if (got == -1 && errno == EINTR) {
            continue;
        }
        if (got == -1) {
            fprintf(stderr, "mysh: wait: pid %lld is not a child of this shell\n", val);
            return 127;
        }
        return decode_wait_status(status);
    }
}
