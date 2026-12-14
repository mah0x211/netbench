CC ?= cc
CFLAGS ?= -O2
# Kept apart from CFLAGS so that overriding CFLAGS keeps the language level
# and the warnings.
NB_CFLAGS := -std=c11 -Wall -Wextra -Werror -pedantic
CPPFLAGS += -D_POSIX_C_SOURCE=200809L -Ilib

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
CPPFLAGS += -D_DARWIN_C_SOURCE
endif

BUILD_DIR := build
LIB_OBJECTS := $(BUILD_DIR)/nbp.o
TEST_OBJECTS := $(BUILD_DIR)/test_nbp.o
TEST_BINARY := $(BUILD_DIR)/test_nbp

.PHONY: build check clean

build: $(LIB_OBJECTS) $(TEST_BINARY)

check: build
	$(TEST_BINARY)

$(BUILD_DIR)/nbp.o: lib/nbp.c lib/nbp.h
	mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(NB_CFLAGS) $(CFLAGS) -c lib/nbp.c -o $@

$(BUILD_DIR)/test_nbp.o: tests/test_nbp.c lib/nbp.h
	mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(NB_CFLAGS) $(CFLAGS) -c tests/test_nbp.c -o $@

$(TEST_BINARY): $(TEST_OBJECTS) $(LIB_OBJECTS)
	$(CC) $(NB_CFLAGS) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

clean:
	$(RM) -r $(BUILD_DIR)
