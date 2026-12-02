#include "jobs.h"
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
        fputs(" | ", out);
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

    static const char *const ops[] = {
        [AST_REDIR_IN] = "<",
        [AST_REDIR_OUT] = ">",
        [AST_REDIR_APPEND] = ">>"
    };
    for (size_t i = 0; i < node->redirection_count; ++i) {
        fprintf(out, " %s %s", ops[node->redirections[i].type],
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
int jobs_add(pid_t pgid, const pid_t *pids, size_t count,
             const ast_node_t *node, job_state_t state)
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

    jobs[insert_pos] = (job_t){
        .id = id,
        .pgid = pgid,
        .procs = procs,
        .proc_count = count,
        .state = state,
        .last_status = 0,
        .command = cmd,
        .notified = (state == JOB_RUNNING)
    };
    ++job_count;
    promote_marker(id);
    return id;
}

// разбирает %n, %+, %-, NULL
int jobs_resolve(const char *spec)
{
    if (spec == NULL || spec[0] == '\0' || strcmp(spec, "%+") == 0 ||
        strcmp(spec, "%") == 0) {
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
            current_id = find_job(previous_id) != NULL
                ? previous_id : pick_fallback_id(0);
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

    if (any_running) {// хоть один процесс ещё крутится — всё задание в работе
        job->state = JOB_RUNNING;
    } else if (any_stopped) { // живых нет, но есть на паузе — ставим Stopped и даём +
        if (job->state != JOB_STOPPED) {
            job->notified = false;
            promote_marker(job->id);
        }
        job->state = JOB_STOPPED;
    } else {// все вышли — задание готово, запоминаем код последнего в цепочке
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
    case JOB_DONE:    return "Done";
    }
    return "Unknown";
}

// выводит строчку про задание в формате [1]+ Running
static void print_job_line(const job_t *job)
{
    const char *suffix = job->state == JOB_RUNNING ? " &" : "";
    dprintf(STDOUT_FILENO, "[%d]%c  %-24s%s%s\n",
            job->id, marker_for(job->id), state_name(job->state),
            job->command, suffix);
}

// перед новым приглашением сообщает о сменивших статус и подчищает Done
void jobs_notify(void)
{
    jobs_poll();
    for (size_t i = 0; i < job_count; ) {
        if (jobs[i].state != JOB_RUNNING && !jobs[i].notified) {
            print_job_line(&jobs[i]);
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
    for (size_t i = 0; i < job_count; ) {
        print_job_line(&jobs[i]);
        jobs[i].notified = true;
        if (jobs[i].state == JOB_DONE) {
            jobs_remove(jobs[i].id);
        } else {
            ++i;
        }
    }
    return 0;
}

// // помечает задание как снова работающее при запуске через fg или bg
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