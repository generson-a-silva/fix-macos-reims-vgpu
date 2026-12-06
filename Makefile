CC     ?= gcc
CFLAGS ?= -O2 -Wall -Wextra
STRICT  = -Wall -Wextra -Werror

libreims_pascal_fix.so: src/reims_pascal_fix.c
	$(CC) $(CFLAGS) -pthread -shared -fPIC -fvisibility=hidden -o $@ $<

tests/build/libreims_pascal_fix.so: src/reims_pascal_fix.c
	@mkdir -p tests/build
	$(CC) -O2 $(STRICT) -pthread -shared -fPIC -fvisibility=hidden -o $@ $<

tests/build/multi-instance: tests/multi-instance.c
	@mkdir -p tests/build
	$(CC) -O2 $(STRICT) -pthread -o $@ $< -lvulkan

# Needs a Vulkan driver, the loader (libvulkan) and vulkaninfo.
test: tests/build/libreims_pascal_fix.so tests/build/multi-instance
	tests/check.sh

clean:
	rm -rf libreims_pascal_fix.so tests/build

.PHONY: test clean
