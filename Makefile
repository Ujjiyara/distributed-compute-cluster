# Distributed Compute Cluster
#
#   make            build scheduler, worker and client (whichever have sources)
#   make test       build and run the shared-code tests
#   make clean
#
# Sources:  src/common/*.c is linked into every program.
#           src/<program>/*.c holds that program's own code.

CC      ?= cc
CFLAGS  ?= -std=c11 -O2 -g -Wall -Wextra -Wpedantic -Wshadow
CPPFLAGS += -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -Isrc/common
LDLIBS  += -pthread

BUILD := build

COMMON_SRC := $(wildcard src/common/*.c)
COMMON_OBJ := $(COMMON_SRC:%.c=$(BUILD)/%.o)

PROGRAMS := scheduler worker client
# Only build programs that have at least one source file yet.
BINS := $(foreach p,$(PROGRAMS),$(if $(wildcard src/$p/*.c),$p))

TEST_SRC := $(wildcard tests/*.c)
TEST_BIN := $(TEST_SRC:tests/%.c=$(BUILD)/tests/%)

.PHONY: all test clean
.SECONDARY:
all: $(BINS)

# $(1) = program name
define PROGRAM_RULE
$(1)_OBJ := $$(patsubst %.c,$(BUILD)/%.o,$$(wildcard src/$(1)/*.c))
$(1): $$($(1)_OBJ) $$(COMMON_OBJ)
	$$(CC) $$(LDFLAGS) -o $$@ $$^ $$(LDLIBS)
endef
$(foreach p,$(BINS),$(eval $(call PROGRAM_RULE,$p)))

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/tests/%: $(BUILD)/tests/%.o $(COMMON_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

test: $(TEST_BIN)
	@for t in $(TEST_BIN); do echo "== $$t"; ./$$t || exit 1; done

clean:
	rm -rf $(BUILD) $(PROGRAMS)

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
