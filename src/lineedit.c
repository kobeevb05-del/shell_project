#include "lineedit.h"
#include "signals.h"
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <termios.h>
#include <unistd.h>

// коды клавиш
enum {
    KEY_ERROR = -2,
    KEY_EOF = -1,
    KEY_CTRL_C = 0x03,
    KEY_CTRL_D = 0x04,
    KEY_CTRL_H = 0x08,
    KEY_ENTER = '\n',
    KEY_ESCAPE = 0x1b,
    KEY_BACKSPACE = 0x7f,
    KEY_LEFT = 256, // больше любого байта
    KEY_RIGHT,
    KEY_UNKNOWN
};

enum { INITIAL_CAPACITY = 128 };

typedef struct {
    char *text;         // строка
    size_t length;      // колво введ символов 
    size_t capacity;    // выделено памяти
    size_t cursor;      // курсор от 0 до length
} editor_t;

static int set_terminal(const struct termios *mode)
{
    int result;
    do {
        // tcsetattr меняет режим терминала
        // TCSADRAIN дожидается вывода на экран
        result = tcsetattr(STDIN_FILENO, TCSADRAIN, mode);
    } while (result == -1 && errno == EINTR);
    return result;
}

// выключает построчный ввод, эхо и сигналы от клавиш
static int enable_raw_mode(struct termios *normal)
{
    if (tcgetattr(STDIN_FILENO, normal) == -1) {
        return -1;
    }
    // программа могла упасть и оставить терминал в raw mode, исправляем
    normal->c_lflag |= ICANON | ECHO | ISIG | IEXTEN;

    struct termios raw = *normal;
    raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG | IEXTEN);
    raw.c_cc[VMIN] = 1;  // read ждёт хотя бы один байт
    raw.c_cc[VTIME] = 0; // без таймаута
    return set_terminal(&raw);
}

static bool write_all(const char *data, size_t size)
{
    while (size > 0) { // пока есть что писать
        ssize_t written = write(STDERR_FILENO, data, size);
        if (written == -1) {
            if (errno == EINTR) { 
                continue; // помешал сигнал, повтор
            }
            return false; // ошибка
        }
        data += written; // пропуск записанного
        size -= (size_t)written; 
    }
    return true;
}

// допечатывает текст справа от курсора и возвращает курсор на место
static bool redraw_tail(const editor_t *editor)
{
    size_t tail = editor->length - editor->cursor;
    if (tail == 0) {
        return true;
    }
    if (!write_all(editor->text + editor->cursor, tail)) {
        return false;
    }
    char move[32]; // хватает на ESC [ <число> D
    int size = snprintf(move, sizeof(move), "\x1b[%zuD", tail);
    return write_all(move, (size_t)size);
}

// Вставляет символ в позицию курсора
static bool insert_char(editor_t *editor, char c)
{
    // оставляем место под сам символ, '\n' и '\0'
    if (editor->length + 3 > editor->capacity) {
        if (editor->capacity > SIZE_MAX / 2) {
            errno = ENOMEM;
            return false;
        }
        char *text = realloc(editor->text, editor->capacity * 2);
        if (text == NULL) {
            return false;
        }
        editor->text = text;
        editor->capacity *= 2;
    }

    // сдвигаем хвост вправо, чтобы освободить место
    char *place = editor->text + editor->cursor;
    memmove(place + 1, place, editor->length - editor->cursor);
    *place = c;
    ++editor->length;
    ++editor->cursor;
    return write_all(&c, 1) && redraw_tail(editor);
}

// Удаляет символ слева от курсора
static bool erase_char(editor_t *editor)
{
    if (editor->cursor == 0) {
        return true; //слева ничего
    }
    char *place = editor->text + editor->cursor;
    memmove(place - 1, place, editor->length - editor->cursor);
    --editor->length;
    --editor->cursor;
    // шаг влево, стереть всё до конца строки, напечатать сдвинутый хвост
    return write_all("\b\x1b[K", 4) && redraw_tail(editor);
}

// 1 - байт прочитан, 0 - конец ввода, -1 - ошибка
static ssize_t read_byte(char *c)
{
    return read(STDIN_FILENO, c, 1);
}

// Разбирает остаток последовательности после ESC
static int read_escape(void)
{
    char c;
    if (read_byte(&c) != 1 || (c != '[' && c != 'O')) {
        return KEY_UNKNOWN;
    }
    // между '[' и последней буквой пропускаем цифры и ';'
    do {
        if (read_byte(&c) != 1) {
            return KEY_UNKNOWN;
        }
    } while ((c >= '0' && c <= '9') || c == ';');

    if (c == 'D') {
        return KEY_LEFT;
    }
    if (c == 'C') {
        return KEY_RIGHT;
    }
    return KEY_UNKNOWN; // остальные клавиши не поддерживаются
}

// Читает одну клавишу и возвращает её код
static int read_key(void)
{
    char c;
    ssize_t count = read_byte(&c);
    while (count == -1 && errno == EINTR) {
        if (signals_consume_sigint()) {
            return KEY_CTRL_C;
        }
        count = read_byte(&c); // помешал другой сигнал, повтор
    }
    if (count == -1) {
        return KEY_ERROR;
    }
    if (count == 0) {
        return KEY_EOF;
    }

    switch (c) {
    case '\r': return KEY_ENTER;
    case KEY_CTRL_H: return KEY_BACKSPACE;
    case KEY_ESCAPE: return read_escape();
    default: return (unsigned char)c; // код от 0 до 255
    }
}

// Основной цикл: прочитать клавишу, выполнить её действие
static lineedit_status_t edit_line(editor_t *editor)
{
    for (;;) {
        int key = read_key();
        bool ok = true;

        switch (key) {
        case KEY_ERROR: return LINEEDIT_ERROR;
        case KEY_EOF: return LINEEDIT_EOF;
        case KEY_ENTER:
            editor->text[editor->length++] = '\n';
            editor->text[editor->length] = '\0';
            return write_all("\n", 1) ? LINEEDIT_OK : LINEEDIT_ERROR;
        case KEY_CTRL_C:
            return write_all("^C\n", 3) ? LINEEDIT_INTERRUPTED : LINEEDIT_ERROR;
        case KEY_CTRL_D:
            if (editor->length == 0) {
                return LINEEDIT_EOF;
            }
            break;
        case KEY_BACKSPACE:
            ok = erase_char(editor);
            break;
        case KEY_LEFT:
            if (editor->cursor > 0) {
                --editor->cursor;
                ok = write_all("\x1b[D", 3); // стрелка <-
            }
            break;
        case KEY_RIGHT:
            if (editor->cursor < editor->length) {
                ++editor->cursor;
                ok = write_all("\x1b[C", 3); // стрелка ->
            }
            break;
        default:
            if (key >= ' ' && key < KEY_LEFT) {
                ok = insert_char(editor, (char)key);
            } // остальные (Ctrl-Z, Ctrl-\, Tab) игнорируем
            break;
        }

        if (!ok) {
            return LINEEDIT_ERROR;
        }
    }
}
// подготовить, запустить edit_line, прибрать за собой
lineedit_status_t lineedit_read(char **line, size_t *length)
{
    *line = NULL;
    *length = 0;

    // создать пустую строку
    editor_t editor = {.capacity = INITIAL_CAPACITY};
    editor.text = malloc(editor.capacity);
    if (editor.text == NULL) {
        return LINEEDIT_ERROR;
    }

    // включить raw mode
    struct termios normal;
    if (enable_raw_mode(&normal) == -1) {
        free(editor.text);
        return LINEEDIT_ERROR;
    }

    lineedit_status_t status = edit_line(&editor); //читает

    // возврат в обычный режим
    int saved_errno = errno;
    if (set_terminal(&normal) == -1 && status != LINEEDIT_ERROR) {
        saved_errno = errno;
        status = LINEEDIT_ERROR;
    }
    if (status == LINEEDIT_OK) {
        *line = editor.text;
        *length = editor.length;
    } else {
        free(editor.text);
    }
    errno = saved_errno;
    return status;
}
