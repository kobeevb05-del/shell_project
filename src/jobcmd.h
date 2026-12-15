#ifndef JOBCMD_H
#define JOBCMD_H
#include "ast.h"
#include "executor.h"

int jobcmd_jobs(const ast_simple_t *command);
int jobcmd_wait(const ast_simple_t *command);
int jobcmd_disown(const ast_simple_t *command);
int jobcmd_kill(const ast_simple_t *command);
int jobcmd_fg(const ast_simple_t *command, shell_state_t *state);
int jobcmd_bg(const ast_simple_t *command, const shell_state_t *state);
int jobcmd_exit(const ast_simple_t *command, shell_state_t *state);

#endif
