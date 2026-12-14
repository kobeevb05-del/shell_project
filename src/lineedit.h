// Редактор строки: посимвольное чтение с терминала в raw mode (termios)
#ifndef LINEEDIT_H
#define LINEEDIT_H

#include <stddef.h>

typedef enum {
    LINEEDIT_OK,          // строка прочитана
    LINEEDIT_EOF,         // Ctrl-D на пустой строке или закрытый терминал
    LINEEDIT_INTERRUPTED, // Ctrl-C, введённое отброшено
    LINEEDIT_ERROR        // ошибка системного вызова, причина в errno
} lineedit_status_t;

// Читает одну строку. При LINEEDIT_OK *line содержит строку вместе с '\n',
// память освобождает вызывающий. В остальных случаях *line == NULL.
lineedit_status_t lineedit_read(char **line, size_t *length);

#endif
