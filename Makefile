CROSS_COMPILE ?=
CC := $(CROSS_COMPILE)gcc

TARGET := gtmt
BUILD_DIR := build

CPPFLAGS += -Iinclude
CFLAGS ?= -Wall -Wextra -O2 -g
CFLAGS += -pthread
LDFLAGS += -pthread
LDLIBS +=

ifeq ($(OS),Windows_NT)
MKDIR_P = powershell -NoProfile -Command "New-Item -ItemType Directory -Force -Path '$(@D)' | Out-Null"
RM_RF = powershell -NoProfile -Command "foreach ($$item in @('$(BUILD_DIR)','$(TARGET)')) { if (Test-Path -LiteralPath $$item) { Remove-Item -Recurse -Force -LiteralPath $$item } }"
else
MKDIR_P = mkdir -p $(@D)
RM_RF = rm -rf $(BUILD_DIR) $(TARGET)
endif

SRCS := main.c \
	$(wildcard src/*.c) \
	$(wildcard driver/*.c)
OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(SRCS))
DEPS := $(OBJS:.o=.d)

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(LDFLAGS) $(OBJS) $(LDLIBS) -o $@

$(BUILD_DIR)/%.o: %.c
	@$(MKDIR_P)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

clean:
	$(RM_RF)

-include $(DEPS)
