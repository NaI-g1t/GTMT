CROSS_COMPILE ?=
CC := $(CROSS_COMPILE)gcc

TARGET := gtmt
BUILD_DIR := build

CPPFLAGS += -Iinclude -Iinclude/driver
CFLAGS ?= -Wall -Wextra -O2 -g
CFLAGS += -pthread
LDFLAGS += -pthread
LDLIBS +=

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
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

clean:
	rm -rf $(BUILD_DIR) $(TARGET)

-include $(DEPS)
