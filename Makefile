TARGET = sinwm
SRC = sinwm.c
PREFIX ?= /usr/local
CC ?= cc
CFLAGS ?= -O2
CFLAGS += -Wall -Wextra
LIBS = $(shell pkg-config --cflags --libs xcb xcb-randr xcb-xinput xcb-xfixes xcb-dpms libpng)

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(SRC) $(LIBS)

install: $(TARGET)
	install -Dm755 $(TARGET) $(DESTDIR)$(PREFIX)/bin/$(TARGET)

clean:
	rm -f $(TARGET)

.PHONY: all install clean
