#ifndef SIGNALS_H
#define SIGNALS_H

#include <signal.h>

// SIGCHLD для автоматического удаления фоновых процессов
int signals_init_background(void);

// временно блокирует SIGCHLD, чтобы не перехватить статус нефоновой команды
int signals_block_chld(sigset_t *old_mask);

// возврат маски
int signals_restore_mask(const sigset_t *old_mask);

#endif