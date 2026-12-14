CC ?= cc
CFLAGS ?= -O2
# Kept apart from CFLAGS so that overriding CFLAGS keeps the language level
# and the warnings.
NB_CFLAGS := -std=c11 -Wall -Wextra -Werror -pedantic
CPPFLAGS += -D_POSIX_C_SOURCE=200809L -Ilib
PYTHON ?= python3

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
NB_PLATFORM := darwin
NB_EV_BACKENDS := kqueue poll
CPPFLAGS += -D_DARWIN_C_SOURCE
else ifeq ($(UNAME_S),Linux)
NB_PLATFORM := linux
NB_EV_BACKENDS := epoll poll
else
$(error unsupported platform: $(UNAME_S))
endif

BUILD_DIR := build
NB_COMPILE = $(CC) $(CPPFLAGS) $(NB_CFLAGS) $(CFLAGS)
LIB_HEADERS := $(wildcard lib/*.h)

# Target config.mk files add rules, so name the default goal explicitly.
.DEFAULT_GOAL := setup

# Targets: every targets/<name>/config.mk declares a benchmark target (see
# doc/targets.md). Only targets that support this platform are built.
TARGETS := $(sort $(patsubst targets/%/config.mk,%,$(wildcard targets/*/config.mk)))
include $(wildcard targets/*/config.mk)
NB_ACTIVE := $(foreach t,$(TARGETS),$(if $(filter $(NB_PLATFORM),$($(t)_PLATFORMS)),$(t)))
TARGET_BUILDS := $(foreach t,$(NB_ACTIVE),$($(t)_BUILD))
TARGET_DEPS := $(foreach t,$(NB_ACTIVE),$($(t)_DEPS))
TARGET_VARIANTS := $(foreach t,$(NB_ACTIVE),$(foreach v,$($(t)_VARIANTS),$(t):$(v):$($(t)_ROLE)))

TEST_BINARIES := $(BUILD_DIR)/test_nbp $(foreach b,$(NB_EV_BACKENDS),$(BUILD_DIR)/test_ev_$(b))

# Load generator. It uses the platform's native readiness mechanism and the
# pinned HdrHistogram_c core fetched by scripts/fetch-deps.sh.
HDR_DIR := deps/HdrHistogram_c
HDR_STAMP := $(HDR_DIR)/.revision
NB_GEN_BACKEND := $(firstword $(NB_EV_BACKENDS))
NBGEN := $(BUILD_DIR)/generator/nbgen
NBGEN_OBJECTS := $(patsubst generator/%.c,$(BUILD_DIR)/generator/%.o,$(wildcard generator/*.c))

.PHONY: setup build check list notes clean
# Keep objects built through pattern rules instead of deleting them as
# intermediates.
.SECONDARY:

setup: $(HDR_STAMP) $(TARGET_DEPS)

build: $(TEST_BINARIES) $(TARGET_BUILDS) $(NBGEN)

check: build
	@for t in $(TEST_BINARIES); do $$t || exit 1; done
	$(PYTHON) tests/selftest_conformance.py
	$(PYTHON) tests/check_targets.py $(TARGET_VARIANTS)
	@$(MAKE) -s --no-print-directory notes >/dev/null
	$(PYTHON) tests/check_generator.py $(NBGEN) c-ref $(firstword $(c-ref_VARIANTS))

list:
	@for tv in $(TARGET_VARIANTS); do printf '%s\n' "$$tv"; done

# One line per active target: name, a tab, then its <name>_NOTES.
# Notes are free text: quote them for the shell, single quotes included.
notes:
	@$(foreach t,$(NB_ACTIVE),printf '%s\t%s\n' '$(t)' '$(subst ','\'',$($(t)_NOTES))';)

$(BUILD_DIR)/lib/%.o: lib/%.c $(LIB_HEADERS)
	@mkdir -p $(@D)
	$(NB_COMPILE) -c $< -o $@

$(BUILD_DIR)/test_nbp: tests/test_nbp.c $(BUILD_DIR)/lib/nbp.o
	@mkdir -p $(@D)
	$(NB_COMPILE) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD_DIR)/test_ev_%: tests/test_ev.c $(BUILD_DIR)/lib/ev_%.o
	@mkdir -p $(@D)
	$(NB_COMPILE) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(HDR_STAMP): scripts/fetch-deps.sh
	sh scripts/fetch-deps.sh

# Third-party code is compiled without the project's warning flags.
$(BUILD_DIR)/deps/hdr_histogram.o: $(HDR_STAMP)
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) -std=c11 $(CFLAGS) -I$(HDR_DIR)/include -c $(HDR_DIR)/src/hdr_histogram.c -o $@

$(BUILD_DIR)/generator/%.o: generator/%.c $(wildcard generator/*.h) $(LIB_HEADERS) $(HDR_STAMP)
	@mkdir -p $(@D)
	$(NB_COMPILE) -pthread -I$(HDR_DIR)/include -c $< -o $@

$(NBGEN): $(NBGEN_OBJECTS) $(BUILD_DIR)/lib/nbp.o $(BUILD_DIR)/lib/ev_$(NB_GEN_BACKEND).o $(BUILD_DIR)/deps/hdr_histogram.o
	$(NB_COMPILE) -pthread $(LDFLAGS) $^ $(LDLIBS) -lm -o $@

clean:
	$(RM) -r $(BUILD_DIR)
