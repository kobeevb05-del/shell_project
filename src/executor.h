#ifndef EXECUTOR_H
#define EXECUTOR_H

#include "ast.h"
#include <stdbool.h>
#include <sys/types.h>

typedef struct {
    int last_status;
    bool should_exit;
    bool interactive;
    pid_t shell_pgid;
    bool exit_warned;
} shell_state_t;

/* Выполняет команду, возвращает её статус. Дерево не освобождает. */
int executor_run(const ast_node_t *node, shell_state_t *state);

#endif
