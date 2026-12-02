# Test programs to submit as jobs. Build with:  make -C tests/jobs
CC     ?= cc
CFLAGS ?= -O2 -Wall -Wextra

PROGS := $(patsubst %.c,%,$(wildcard *.c))

all: $(PROGS)

clean:
	rm -f $(PROGS)

.PHONY: all clean
