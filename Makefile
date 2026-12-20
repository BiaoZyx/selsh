# Selsh build.
#
# Layout:
#   src/     shell sources (src/Selshline has its own build)
#   libs/    support library sources
#   include/ all project headers
#   build/   objects, dependency files and the executable

ifeq ($(origin CC),default)
CC := clang
endif

SRC_DIR := src
LIB_DIR := libs
INC_DIR := include
BLD_DIR := build

TARGET  := $(BLD_DIR)/selsh

CPPFLAGS := -I$(INC_DIR)
OPTFLAGS ?= -O3 -g
LTOFLAGS ?= -flto=full
LLD      := $(shell command -v ld.lld 2>/dev/null)
CFLAGS   := -std=c23 $(OPTFLAGS) $(LTOFLAGS) \
            -Wall -Wextra -Wpedantic \
            -Wno-nullability-extension -Wno-nullability-completeness
DEPFLAGS := -MMD -MP
LDFLAGS  ?= $(LTOFLAGS) $(if $(LLD),-fuse-ld=lld,)
LDLIBS   ?=

SRCS := $(sort $(wildcard $(SRC_DIR)/*.c) $(wildcard $(LIB_DIR)/*.c))
OBJS := $(patsubst $(SRC_DIR)/%.c,$(BLD_DIR)/%.o,$(filter $(SRC_DIR)/%.c,$(SRCS)))
OBJS += $(patsubst $(LIB_DIR)/%.c,$(BLD_DIR)/$(LIB_DIR)/%.o,$(filter $(LIB_DIR)/%.c,$(SRCS)))
DEPS := $(OBJS:.o=.d)

.PHONY: all clean run test print-sources

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BLD_DIR)/%.o: $(SRC_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

$(BLD_DIR)/$(LIB_DIR)/%.o: $(LIB_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

test: $(TARGET)
	@tests/posix.sh /bin/sh
	@if command -v dash >/dev/null 2>&1; then tests/posix.sh dash; fi
	@if command -v yash >/dev/null 2>&1; then tests/posix.sh yash; fi

print-sources:
	@printf '%s\n' $(SRCS)

run: $(TARGET)
	@$(TARGET)

clean:
	rm -rf $(BLD_DIR)

.DELETE_ON_ERROR:

-include $(DEPS)
