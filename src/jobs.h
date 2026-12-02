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

// обновляет состояние процесса pid по статусу waitpid (true, если pid найден)
bool jobs_update_process(pid_t pid, int wait_status);

// обновляет таблицу заданий
void jobs_poll(void);

// печатает уведомления перед приглашением и убирает завершившиеся задания
void jobs_notify(void);

// выводит список всех заданий (для команды jobs) и удаляет показанные Done
int jobs_print_list(void);

// переводит задание в Running и обновляет маркеры +\-
void jobs_mark_running(int id);

// проверяет, есть ли остановленные задания
bool jobs_has_stopped(void);

#endif