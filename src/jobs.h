#ifndef JOBS_H
#define JOBS_H
#include "ast.h"
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

typedef enum { JOB_RUNNING, JOB_STOPPED, JOB_DONE } job_state_t;

// задание в таблицу, из таблицы номер
int jobs_add(pid_t pgid, const pid_t *pids, size_t count, const ast_node_t *node,
             job_state_t state);

// то что ввели, в id
int jobs_resolve(const char *spec);

// только поля задания по id
pid_t jobs_get_pgid(int id);

const char *jobs_get_command(int id);

job_state_t jobs_get_state(int id);

int jobs_get_status(int id);

void jobs_remove(int id); // удалить 1 задание

void jobs_free_all(void);

bool jobs_update_process(pid_t pid, int wait_status);

void jobs_poll(void);

void jobs_notify(void);

int jobs_print_list(void);

void jobs_mark_running(int id);

int jobs_send_signal(int id, int sig);

bool jobs_has_stopped(void);

void jobs_hangup_all(void); // завершает задания при выходе

int jobs_wait_foreground(int id);

int jobs_wait_all(void);

int jobs_wait_target(const char *arg);

#endif
