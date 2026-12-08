CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -Werror
VULKAN_INC := $(shell if [ -f /usr/include/vulkan/vk_layer.h ]; then echo ""; \
               elif [ -d third_party/Vulkan-Headers/include ]; then echo "-Ithird_party/Vulkan-Headers/include"; \
               else echo ""; fi)

.PHONY: all test clean install install-heroic uninstall uninstall-heroic

all: libframelock.so

libframelock.so: framelock.c limiter.h
	$(CC) $(CFLAGS) -fPIC -shared -fvisibility=hidden $(VULKAN_INC) -o $@ framelock.c -lm -lpthread

test_limiter: test_limiter.c limiter.h
	$(CC) $(CFLAGS) -o $@ test_limiter.c -lm -lpthread

test_layer: test_layer.c libframelock.so
	$(CC) $(CFLAGS) $(VULKAN_INC) -o $@ test_layer.c -ldl -lm -lpthread

test: test_limiter test_layer
	./test_limiter
	./test_layer

install: libframelock.so
	./install.sh --native

install-heroic: libframelock.so
	./install.sh --heroic

uninstall:
	./uninstall.sh --native

uninstall-heroic:
	./uninstall.sh --heroic

clean:
	rm -f libframelock.so test_limiter test_layer
