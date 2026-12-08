#include "parser.h"
#include "executor.h"
#include "jobs.h"
#include "signals.h"
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// читает одну строку из потока с повтором при сигнале EINTR (или прерыванием по SIGINT)
static ssize_t read_line(char **line, size_t *capacity, FILE *stream,
                         bool break_on_sigint) {
    for (;;) {
        errno = 0;
        ssize_t result = getline(line, capacity, stream);

        if (result >= 0 || feof(stream)) {
            return result;
        }

        if (errno != EINTR) {
            return -1;
        }

        clearerr(stream);
        if (break_on_sigint && signals_consume_sigint()) {
            return -2;
        }
    }
}

// добавляет прочитанную строку в общий динамический буфер команды
static bool append_chunk(char **buffer, size_t *length, size_t *capacity,
                         const char *chunk, size_t chunk_size) {
    if (chunk_size > SIZE_MAX - *length - 1) {
        errno = ENOMEM;
        return false;
    }

    size_t required = *length + chunk_size + 1;
    if (required > *capacity) {
        size_t new_capacity = *capacity == 0 ? 256 : *capacity;
        while (new_capacity < required) {
            if (new_capacity > SIZE_MAX / 2) {
                new_capacity = required;
                break;
            }
            new_capacity *= 2;
        }

        char *new_buffer = realloc(*buffer, new_capacity);
        if (new_buffer == NULL) {
            errno = ENOMEM;
            return false;
        }

        *buffer = new_buffer;
        *capacity = new_capacity;
    }

    memcpy(*buffer + *length, chunk, chunk_size);
    *length += chunk_size;
    (*buffer)[*length] = '\0';
    return true;
}

// читает весь ввод целиком (для файла или канала, не с клавиатуры)
static char *read_all(FILE *stream) {
    char *line = NULL;
    size_t line_capacity = 0;

    char *buffer = NULL;
    size_t length = 0;
    size_t capacity = 0;

    ssize_t bytes;

    while ((bytes = read_line(&line, &line_capacity, stream, false)) >= 0) {
        if (!append_chunk(&buffer, &length, &capacity, line, (size_t)bytes)) {
            free(line);
            free(buffer);
            return NULL;
        }
    }

    int saved_errno = errno;
    bool read_failed = !feof(stream);
    free(line);

    if (read_failed) {
        free(buffer);
        errno = saved_errno != 0 ? saved_errno : EIO;
        return NULL;
    }

    if (buffer == NULL) {
        buffer = calloc(1, 1);
    }

    return buffer;
}

static bool is_op_char(char c) {
    return c == '|' || c == '&' || c == ';' || c == '(' || c == ')' ||
           c == '<' || c == '>';
}

// пропускает экранированные переносы строки вида \ + \n между символами оператора
static size_t skip_line_cont(const char *input, size_t index) {
    while (input[index] == '\\' && input[index + 1] == '\n') {
        index += 2;
    }
    return index;
}

// обновляет счётчик скобок и сообщает, ждёт ли оператор правую часть после \n
static bool consume_operator(const char *input, size_t *index, int *paren_depth) {
    char c = input[*index];
    if (c == '(') {
        ++(*paren_depth);
        return false;
    }
    if (c == ')') {
        if (*paren_depth > 0) {
            --(*paren_depth);
        }
        return false;
    }
    if (c == '|') {
        size_t next = skip_line_cont(input, *index + 1);
        if (input[next] == '|' || input[next] == '&') {
            *index = next;
        }
        return true;
    }
    if (c == '&') {
        size_t next = skip_line_cont(input, *index + 1);
        if (input[next] == '&') {
            *index = next;
            return true;
        }
        if (input[next] == '>') {
            size_t next2 = skip_line_cont(input, next + 1);
            *index = input[next2] == '>' ? next2 : next;
        }
        return false;
    }
    if (c == '<' || c == '>') {
        size_t next = skip_line_cont(input, *index + 1);
        if (input[next] == '>') {
            *index = next;
        }
    }
    return false;
}

// проверяет, закончилась ли команда
static bool needs_continuation(const char *input) {
    char quote = '\0';
    bool word_start = true;
    bool line_cont = false;
    bool pending_op = false; // ждём команду после |, |&, && или ||
    int paren_depth = 0;     // сколько '(' ещё не закрыто

    for (size_t i = 0; input[i] != '\0'; ++i) {
        char c = input[i];
        line_cont = false;

        if (quote == '\'') {
            if (c == '\'') {
                quote = '\0';
            }
            word_start = false;
            continue;
        }

        if (quote == '"') {
            if (c == '\\') {
                if (input[i + 1] == '\n') {
                    line_cont = true;
                    ++i;
                } else if (input[i + 1] != '\0') {
                    ++i;
                }
            } else if (c == '"') {
                quote = '\0';
            }
            word_start = false;
            continue;
        }

        if (word_start && c == '#') {
            while (input[i] != '\0' && input[i] != '\n') {
                ++i;
            }
            if (input[i] == '\0') {
                break;
            }
            word_start = true;
            continue;
        }

        if (c == ' ' || c == '\t' || c == '\n') {
            word_start = true;
            continue;
        }

        if (is_op_char(c)) {
            word_start = true;
            pending_op = consume_operator(input, &i, &paren_depth);
            continue;
        }

        if (c == '\'' || c == '"') {
            quote = c;
            word_start = false;
            pending_op = false;
        } else if (c == '\\') {
            if (input[i + 1] == '\n') {
                line_cont = true;
                ++i;
            } else if (input[i + 1] == '\0') {
                line_cont = true;
            } else {
                ++i;
                word_start = false;
                pending_op = false;
            }
        } else {
            word_start = false;
            pending_op = false;
        }
    }

    return line_cont || quote != '\0' || paren_depth > 0 || pending_op; // ждём \, кавычку, ')' или правую часть | / |& / && / ||
}

// выводит приглашение (<текущий_каталог>$  или > ) в stderr по ТЗ
static bool print_prompt(bool continuation) {
    if (continuation) {
        return fputs("> ", stderr) != EOF && fflush(stderr) != EOF;
    }

    size_t cap = 256;
    char *cwd = malloc(cap);
    while (cwd != NULL) {
        if (getcwd(cwd, cap) != NULL) {
            bool ok = fprintf(stderr, "%s$ ", cwd) >= 0 && fflush(stderr) != EOF;
            free(cwd);
            return ok;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno != ERANGE || cap > SIZE_MAX / 2) {
            break;
        }
        cap *= 2;
        char *grown = realloc(cwd, cap);
        if (grown == NULL) {
            break;
        }
        cwd = grown;
    }
    free(cwd);
    return fputs("?$ ", stderr) != EOF && fflush(stderr) != EOF;
}

// чтение интерактивной команды
static char *read_interactive_command(char **line, size_t *line_capacity,
                                      bool *eof_reached, int *error_code) {
    char *buffer = NULL;
    size_t length = 0;
    size_t capacity = 0;
    bool continuation = false;

    *eof_reached = false;
    *error_code = 0;
    signals_consume_sigint();

    for (;;) {
        if (!print_prompt(continuation)) {
            fputs("mysh: output: failed to write prompt\n", stderr);
            free(buffer);
            *error_code = 1;
            return NULL;
        }

        ssize_t bytes = read_line(line, line_capacity, stdin, true);
        if (bytes == -2) {
            length = 0;
            if (buffer != NULL) {
                buffer[0] = '\0';
            }
            continuation = false;
            fputc('\n', stderr);
            continue;
        }
        if (bytes < 0) {
            if (feof(stdin)) {
                fputc('\n', stderr);
                *eof_reached = true;
                return buffer;
            }
            int saved_errno = errno != 0 ? errno : EIO;
            fprintf(stderr, "mysh: input: %s\n", strerror(saved_errno));
            free(buffer);
            *error_code = 1;
            return NULL;
        }

        if (!append_chunk(&buffer, &length, &capacity, *line, (size_t)bytes)) {
            fprintf(stderr, "mysh: input: %s\n", strerror(errno));
            free(buffer);
            *error_code = 1;
            return NULL;
        }

        if (!needs_continuation(buffer)) {
            return buffer;
        }
        continuation = true;
    }
}

static void print_tokens(const token_list_t *tokens) {
    for (size_t i = 0; i < tokens->count; ++i) {
        const token_t *token = &tokens->tokens[i];

        printf("%zu: %-13s",
               token->position,
               token_type_name(token->type));

        if (token->lexeme != NULL) {
            putchar(' ');
            ast_print_quoted(stdout, token->lexeme);
        }

        putchar('\n');
    }
}

typedef enum { MODE_NORMAL, MODE_TOKENS, MODE_AST } input_mode_t;

// лексер -> парсер -> исполнитель и освобождение памяти
static int process_input(const char *input, input_mode_t mode, shell_state_t *state) {
    token_list_t tokens;
    lexer_error_t lex_error;
    int command_status = 0;

    if (!lexer_tokenize(input, &tokens, &lex_error)) {
        fprintf(stderr, "mysh: lexer: byte %zu: %s\n",
                lex_error.position, lex_error.message);
        state->last_status = 2;
        return 2;
    }

    if (mode == MODE_TOKENS) {
        print_tokens(&tokens);
    } else {
        parser_result_t result = parser_parse(&tokens);
        if (!result.ok) {
            fprintf(stderr, "mysh: parser: byte %zu: %s\n",
                    result.error.position, result.error.message);
            token_list_free(&tokens);
            state->last_status = 2;
            return 2;
        }

        ast_node_t *root = result.tree;

        if (mode == MODE_AST) {
            ast_node_print(stdout, root);
        } else {
            command_status = executor_run(root, state);
        }
        ast_node_free(root);
    }
    token_list_free(&tokens);

    if (ferror(stdout) || fflush(stdout) == EOF) {
        fputs("mysh: output: write failed\n", stderr);
        state->last_status = 1;
        return 1;
    }
    return command_status;
}

// разбор аргументов запуска и выбор интерактивного или обычного режима
int main(int argc, char **argv) {
    char *input = NULL;
    input_mode_t mode = MODE_NORMAL;
    int arg = 1;
    if (arg < argc && strcmp(argv[arg], "--dump-tokens") == 0) {
        mode = MODE_TOKENS;
        ++arg;
    } else if (arg < argc && strcmp(argv[arg], "--dump-ast") == 0) {
        mode = MODE_AST;
        ++arg;
    }
    bool read_from_stdin = arg == argc;
    if (!read_from_stdin) {
        if (argc - arg != 2 || strcmp(argv[arg], "-c") != 0) {
            fprintf(stderr, "usage: %s [--dump-tokens | --dump-ast] [-c command]\n",
                    argv[0]);
            return 2;
        }
        input = argv[arg + 1];
    }

    if (read_from_stdin && argc == 1 && isatty(STDIN_FILENO)) {
        char *line = NULL;
        size_t capacity = 0;
        shell_state_t state = { .interactive = true };
        if (signals_init_interactive(&state.shell_pgid) != 0) {
            return 1;
        }

        for (;;) {
            jobs_notify();
            bool eof_reached = false;
            int read_error = 0;
            char *command = read_interactive_command(&line, &capacity,
                                                     &eof_reached, &read_error);
            if (read_error != 0) {
                state.last_status = read_error;
                break;
            }
            if (command != NULL) {
                process_input(command, mode, &state);
                free(command);
            }
            if (eof_reached || state.should_exit) {
                break;
            }
        }

        jobs_hangup_all();
        jobs_free_all();
        return state.last_status;
    }

    if (read_from_stdin) {
        input = read_all(stdin);

        if (input == NULL) {
            fprintf(stderr, "mysh: input: %s\n", strerror(errno));
            return 1;
        }
    }

    if (signals_init_noninteractive() != 0) {
        if (read_from_stdin) {
            free(input);
        }
        return 1;
    }

    shell_state_t state = {
        .interactive = false,
        .shell_pgid = getpgrp()
    };
    int result = process_input(input, mode, &state);
    jobs_free_all();

    if (read_from_stdin) {
        free(input);
    }

    return result;
}
