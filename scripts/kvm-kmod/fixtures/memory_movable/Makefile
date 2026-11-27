CC=cc
CFLAGS?=-O2 -Wall -Wextra

all: memory_movable

memory_movable: memory_movable.c
	${CC} ${CPPFLAGS} ${CFLAGS} ${LDFLAGS} -o $@ memory_movable.c ${LDLIBS}

clean:
	rm -f memory_movable

.PHONY: all clean
