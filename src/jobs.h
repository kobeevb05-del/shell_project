#ifndef JOBS_H
#define JOBS_H
#include "ast.h"
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

typedef enum {
    JOB_RUNNING,
    JOB_STOPPED,
    JOB_DONE
} job_state_t;

// задание в таблицу, из таблицы номер
int jobs_add(pid_t pgid, const pid_t *pids, size_t count,
             const ast_node_t *node, job_state_t state);

// то что ввели, в id
int jobs_resolve(const char *spec);

// только поля задания по id
pid_t jobs_get_pgid(int id);
const char *jobs_get_command(int id);
job_state_t jobs_get_state(int id);
int jobs_get_status(int id);
void jobs_remove(int id); // удалить 1 задание

// освобождение таблицы
void jobs_free_all(void);

#endif