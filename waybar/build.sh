make -C ~/.config/waybar calendar &&
cc -std=c11 -Wall -Wextra -D_POSIX_C_SOURCE=200809L $(pkg-config --cflags glib-2.0) \
    ~/.config/waybar/calendar/notes.c ~/.config/waybar/calendar/test_notes.c \
    $(pkg-config --libs glib-2.0) -o /tmp/test_notes && /tmp/test_notes && rm -f /tmp/test_notes
