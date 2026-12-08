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
for proc in waybar waybar-sidebar waybar-calendar; do
    if pgrep -u "$uid" -x "$proc" >/dev/null 2>&1; then
        pkill -TERM -u "$uid" -x "$proc"
    fi
done

for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
    if ! pgrep -u "$uid" -x waybar >/dev/null 2>&1 &&
       ! pgrep -u "$uid" -x waybar-sidebar >/dev/null 2>&1 &&
       ! pgrep -u "$uid" -x waybar-calendar >/dev/null 2>&1; then
        break
    fi
    sleep 0.1
done

for proc in waybar waybar-sidebar waybar-calendar; do
    if pgrep -u "$uid" -x "$proc" >/dev/null 2>&1; then
        pkill -KILL -u "$uid" -x "$proc"
    fi
done

waybar_dir="$HOME/.config/waybar"
if command -v make >/dev/null 2>&1 && [[ -f "$waybar_dir/Makefile" ]]; then
    for mod in sidebar calendar; do
        mod_dir="$waybar_dir/$mod"
        mod_bin="$waybar_dir/bin/waybar-$mod"
        if [[ ! -d "$mod_dir" ]]; then
            continue
        fi
        need_build=0
        if [[ ! -x "$mod_bin" ]]; then
            need_build=1
        else
            for src in "$mod_dir"/*.c "$mod_dir"/*.h "$waybar_dir"/Makefile; do
                if [[ -e "$src" && "$src" -nt "$mod_bin" ]]; then
                    need_build=1
                    break
                fi
            done
        fi
        if (( need_build == 1 )); then
            if ! make -C "$waybar_dir" "$mod" >&2; then
                printf 'Warning: failed to build %s\n' "$mod_bin" >&2
            fi
        fi
    done
fi

nohup waybar >/dev/null 2>&1 &
