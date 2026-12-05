CC ?= gcc
PYTHON ?= python3
# -O1 keeps the generated functions as straight-line code;
# -fno-ipa-icf stops the compiler from merging similar functions.
CFLAGS ?= -O1 -Wall -Wextra
CFLAGS += -fno-ipa-icf -pthread

all: wakeburst

funcs.c: gen_funcs.py
	$(PYTHON) gen_funcs.py > $@

wakeburst: wakeburst.c funcs.c
	$(CC) $(CFLAGS) -o $@ wakeburst.c funcs.c

clean:
	rm -f wakeburst funcs.c

.PHONY: all clean
