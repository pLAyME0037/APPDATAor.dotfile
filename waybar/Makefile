CC          := cc
WARN_CFLAGS := -std=c11 -O9 -Wall -Wextra -Werror=implicit-function-declaration \
               -Werror=return-type -D_POSIX_C_SOURCE=200809L

BIN_DIR     := bin
SIDEBAR_BIN := $(BIN_DIR)/waybar-sidebar
CAL_BIN     := $(BIN_DIR)/waybar-calendar
CAL_TEST    := $(BIN_DIR)/test-waybar-calendar

SIDEBAR_HDRS := sidebar/sidebar.h
SIDEBAR_SRCS := sidebar/main.c sidebar/power.c sidebar/audio.c \
                sidebar/wifi.c sidebar/bluetooth.c sidebar/tray.c sidebar/extra.c
SIDEBAR_PKGS := gtk4 gtk4-layer-shell-0 libpulse libcurl gio-2.0 gio-unix-2.0

CAL_HDRS      := calendar/notes.h
CAL_SRCS      := calendar/main.c calendar/notes.c
CAL_PKGS      := gtk4 gtk4-layer-shell-0 gio-2.0

CAL_TEST_SRCS := calendar/test_notes.c calendar/notes.c
CAL_TEST_PKGS := gio-2.0

.PHONY: all sidebar calendar test clean

all: $(SIDEBAR_BIN) $(CAL_BIN)

sidebar: $(SIDEBAR_BIN)

calendar: $(CAL_BIN)

test: $(CAL_TEST)
	./$(CAL_TEST)

$(SIDEBAR_BIN): $(SIDEBAR_SRCS) $(SIDEBAR_HDRS) Makefile
	@pkg-config --exists $(SIDEBAR_PKGS)
	@mkdir -p $(dir $@)
	$(CC) $(WARN_CFLAGS) $$(pkg-config --cflags $(SIDEBAR_PKGS)) \
		$(SIDEBAR_SRCS) -o $@ $$(pkg-config --libs $(SIDEBAR_PKGS)) -lm -lpthread

$(CAL_BIN): $(CAL_SRCS) $(CAL_HDRS) Makefile
	@pkg-config --exists $(CAL_PKGS)
	@mkdir -p $(dir $@)
	$(CC) $(WARN_CFLAGS) $$(pkg-config --cflags $(CAL_PKGS)) \
		$(CAL_SRCS) -o $@ $$(pkg-config --libs $(CAL_PKGS))

$(CAL_TEST): $(CAL_TEST_SRCS) $(CAL_HDRS) Makefile
	@pkg-config --exists $(CAL_TEST_PKGS)
	@mkdir -p $(dir $@)
	$(CC) $(WARN_CFLAGS) $$(pkg-config --cflags $(CAL_TEST_PKGS)) \
		$(CAL_TEST_SRCS) -o $@ $$(pkg-config --libs $(CAL_TEST_PKGS))

clean:
	rm -f $(SIDEBAR_BIN) $(CAL_BIN) $(CAL_TEST)
