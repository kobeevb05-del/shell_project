#ifndef AST_H
#define AST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

typedef enum {
    AST_SIMPLE,     // простая команда: имя, аргументы и перенаправления
                    // echo hi > out
    AST_PIPE,       // Конвейер: соединяет левую и правую команды через | или |&

    AST_AND,        // &&: правую часть выполняют при успехе левой
                    // mkdir dir && cd dir
    AST_OR,         // ||: правую часть выполняют при ошибке левой
                    // cat file || echo error
    AST_SEQUENCE,   // последовательность команд: одна после другой
                    // echo one; echo two
    AST_BACKGROUND, // конструкция с &: дочернее поддерево предназначено для фонового выполнения
                    // sleep 10 &
    AST_SUBSHELL    // группа в круглых скобках, предназначенная для подоболочки
                    // (echo one; echo two)
} ast_type_t;

typedef enum {
    AST_REDIR_IN,
    AST_REDIR_OUT,
    AST_REDIR_APPEND,
    AST_REDIR_RW,
    AST_REDIR_ALL,
    AST_REDIR_ALL_APP
} ast_redir_type_t;

typedef struct {
    ast_redir_type_t type;
    char *path;
} ast_redirection_t;

typedef struct {
    char **argv;
    size_t argc;
} ast_simple_t;

//узел владеет командой или потомками, а также путями перенаправлений
typedef struct ast_node {
    ast_type_t type;
    ast_redirection_t *redirections;
    size_t redirection_count; // для простых команд и для  sud_shell
    union {
        ast_simple_t *simple;
        struct {
            struct ast_node *left;
            struct ast_node *right;
            bool pipe_stderr;
        } binary;
        struct ast_node *child;
    } data;
} ast_node_t;

//конструкторы принимают владение аргументами только при успехе
ast_node_t *ast_node_new_simple(ast_simple_t *command);
ast_node_t *ast_node_new_binary(ast_type_t type, ast_node_t *left, ast_node_t *right);
ast_node_t *ast_node_new_unary(ast_type_t type, ast_node_t *child);

//копирует путь. При ошибке возвращает false и оставляет узел прежним
bool ast_node_add_redirection(ast_node_t *node, ast_redir_type_t type, const char *path);

void ast_simple_free(ast_simple_t *command);
void ast_node_free(ast_node_t *node);

const char *ast_redir_symbol(ast_redir_type_t type);
void ast_print_quoted(FILE *output, const char *text);
void ast_simple_print(FILE *output, const ast_simple_t *command);
void ast_node_print(FILE *output, const ast_node_t *node);

#endif
