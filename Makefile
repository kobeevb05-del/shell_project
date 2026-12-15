CC = gcc
CFLAGS = -Wall -Wextra -std=c23 -D_POSIX_C_SOURCE=200809L
TARGET = mysh
SOURCES = src/main.c src/lexer.c src/ast.c src/parser.c src/executor.c
HEADERS = src/token.h src/lexer.h src/ast.h src/parser.h src/executor.h
SOURCES += src/comm.c
HEADERS += src/comm.h
SOURCES += src/redir.c src/signals.c
HEADERS += src/redir.h src/signals.h
SOURCES += src/jobs.c
HEADERS += src/jobs.h
SOURCES += src/jobcmd.c
HEADERS += src/jobcmd.h
SOURCES += src/lineedit.c
HEADERS += src/lineedit.h
.PHONY: all debug clean test

all: $(TARGET)

$(TARGET): $(SOURCES) $(HEADERS)
	$(CC) $(CFLAGS) $(SOURCES) -o $@

debug:
	$(MAKE) clean
	$(MAKE) CFLAGS="$(CFLAGS) -g -fsanitize=address,undefined" $(TARGET)

test: $(TARGET)
	sh tests/test.sh ./$(TARGET)
	bash tests/test_run.sh ./$(TARGET)

clean:
	rm -f $(TARGET) myshell myshell_dbg mysh_dbg
