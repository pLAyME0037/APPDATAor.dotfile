CC     := gcc
TARGET := ../bin/waybar-sidebar
SRCS   := main.c audio_player.c net_bt.c tray_widgets.c
OBJS   := $(SRCS:.c=.o)
PKGS   := gtk4 gtk4-layer-shell-0 libpulse libcurl gio-2.0 gio-unix-2.0

CFLAGS  := -std=c11 -O2 -Wall -Wextra -Werror=implicit-function-declaration \
           -Werror=return-type -D_POSIX_C_SOURCE=200809L \
           $(shell pkg-config --cflags $(PKGS))
LDFLAGS := $(shell pkg-config --libs $(PKGS)) -lm -lpthread

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(OBJS) -o $@ $(LDFLAGS)

%.o: %.c sidebar.h
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)
