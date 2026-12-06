CC     ?= gcc
CFLAGS ?= -O2 -Wall -Wextra

libreims_pascal_fix.so: src/reims_pascal_fix.c
	$(CC) $(CFLAGS) -shared -fPIC -fvisibility=hidden -o $@ $<

clean:
	rm -f libreims_pascal_fix.so

.PHONY: clean
