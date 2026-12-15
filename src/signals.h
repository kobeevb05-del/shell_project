#ifndef SIGNALS_H
#define SIGNALS_H

#include <signal.h>
#include <stdbool.h>
#include <sys/types.h>

// Настройка сигналов, группы процессов и захват терминала
int signals_init_interactive(pid_t *shell_pgid);

// Настройка SIGCHLD в неинтерактивном режиме
int signals_init_noninteractive(void);

// Сброс обработчиков сигналов по умолчанию в дочернем процессе
int signals_restore_child(void);

// Передача терминала указанной группе процессов (с повтором при EINTR)
int signals_set_terminal_pgrp(pid_t pgid);

// Временно блокирует SIGCHLD, чтобы не пропустить статус запускаемого задания
int signals_block_chld(sigset_t *old_mask);

// Возврат маски
int signals_restore_mask(const sigset_t *old_mask);

// Проверяет и сбрасывает флаг SIGINT (Ctrl-C на приглашении)
bool signals_consume_sigint(void);

// Проверяет и сбрасывает флаг SIGCHLD
bool signals_consume_sigchld(void);

#endif
