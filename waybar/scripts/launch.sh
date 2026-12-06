#!/usr/bin/env bash

set -u

missing=()
for cmd in waybar pkill pgrep; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        missing+=("$cmd")
    fi
done
if (( ${#missing[@]} > 0 )); then
    printf 'Missing required commands: %s\n' "${missing[*]}" >&2
    exit 1
fi

uid="$(id -u)"
for proc in waybar waybar-sidebar; do
    if pgrep -u "$uid" -x "$proc" >/dev/null 2>&1; then
        pkill -TERM -u "$uid" -x "$proc"
    fi
done

for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
    if ! pgrep -u "$uid" -x waybar >/dev/null 2>&1 && ! pgrep -u "$uid" -x waybar-sidebar >/dev/null 2>&1; then
        break
    fi
    sleep 0.1
done

for proc in waybar waybar-sidebar; do
    if pgrep -u "$uid" -x "$proc" >/dev/null 2>&1; then
        pkill -KILL -u "$uid" -x "$proc"
    fi
done

sidebar_bin="$HOME/.config/waybar/bin/waybar-sidebar"
if [[ ! -x "$sidebar_bin" && -f "$HOME/.config/waybar/sidebar/Makefile" ]]; then
    if command -v make >/dev/null 2>&1; then
        if ! make -C "$HOME/.config/waybar/sidebar" >&2; then
            printf 'Warning: failed to build %s\n' "$sidebar_bin" >&2
        fi
    fi
fi

if [[ -x "$sidebar_bin" ]]; then
    nohup "$sidebar_bin" --daemon >/dev/null 2>&1 &
    if command -v gdbus >/dev/null 2>&1; then
        for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30; do
            if gdbus call --session --dest org.freedesktop.DBus \
                --object-path /org/freedesktop/DBus \
                --method org.freedesktop.DBus.NameHasOwner \
                org.kde.StatusNotifierWatcher 2>/dev/null | grep -q 'true'; then
                break
            fi
            sleep 0.05
        done
    else
        sleep 0.15
    fi
fi

nohup waybar >/dev/null 2>&1 &
