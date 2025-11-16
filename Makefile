PLUGIN_NAME := copilot
SRC_DIR := src
OBJ_DIR := build
SOURCES := $(SRC_DIR)/copilot-plugin.c
OBJECTS := $(patsubst $(SRC_DIR)/%.c,$(OBJ_DIR)/%.o,$(SOURCES))

CC ?= gcc
CFLAGS ?= -O2
CFLAGS += -std=c11 -Wall -Wextra -Wno-unused-parameter
CPPFLAGS += $(shell pkg-config --cflags geany libsoup-3.0 json-glib-1.0)
LDFLAGS += $(shell pkg-config --libs geany libsoup-3.0 json-glib-1.0)
LIBDIR ?= $(shell pkg-config --variable=libdir geany)
TARGET := $(PLUGIN_NAME).so

all: $(TARGET)

$(TARGET): $(OBJECTS)
	$(CC) -shared -o $@ $^ $(LDFLAGS)

$(OBJ_DIR):
	mkdir -p $@

$(OBJ_DIR)/%.o: $(SRC_DIR)/%.c | $(OBJ_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -fPIC -c $< -o $@

install: $(TARGET)
	install -d "$(DESTDIR)$(LIBDIR)/geany"
	install -m 755 $(TARGET) "$(DESTDIR)$(LIBDIR)/geany/"

uninstall:
	rm -f "$(DESTDIR)$(LIBDIR)/geany/$(TARGET)"

clean:
	rm -rf $(OBJ_DIR) $(TARGET)

.PHONY: all clean install uninstall
