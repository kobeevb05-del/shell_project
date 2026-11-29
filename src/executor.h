#ifndef EXECUTOR_H
#define EXECUTOR_H

#include "ast.h"
#include <stdbool.h>

typedef struct {
    int last_status;
    bool should_exit;
} shell_state_t;

/* Выполняет команду, возвращает её статус. Дерево не освобождает. */
int executor_run(const ast_node_t *node, shell_state_t *state);

#endif