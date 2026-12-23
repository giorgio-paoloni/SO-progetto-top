CC      ?= gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -Wall -Wextra
CPPFLAGS += -D_GNU_SOURCE -D_XOPEN_SOURCE_EXTENDED
# pkg-config se presente, altrimenti il nome classico della libreria
NCURSES := $(shell pkg-config --libs ncursesw 2>/dev/null || echo -lncursesw -ltinfo)

all: bot

bot: main.o tui.o proc.o segnali.o
	$(CC) $(CFLAGS) $(LDFLAGS) $^ -o $@ $(NCURSES)

test_proc: test_proc.o proc.o segnali.o
	$(CC) $(CFLAGS) $(LDFLAGS) $^ -o $@

%.o: %.c proc.h segnali.h tui.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

test: test_proc
	./test_proc

run: bot
	./bot

clean:
	rm -f *.o bot test_proc

.PHONY: all test run clean
