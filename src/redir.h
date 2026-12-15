#ifndef REDIR_H
#define REDIR_H
#include "ast.h"

int redir_dup2(int source, int target);

int redir_apply(const ast_node_t *node);

int redir_save_std(const ast_node_t *node, int saved[3]);

int redir_restore_std(const int saved[3]);

#endif
