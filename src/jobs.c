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