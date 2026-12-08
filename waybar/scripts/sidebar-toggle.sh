#!/usr/bin/env bash

set -u

waybar_dir="$HOME/.config/waybar"
sidebar_dir="$waybar_dir/sidebar"
sidebar_bin="$waybar_dir/bin/waybar-sidebar"

check_need_build() {
    if [[ ! -x "$sidebar_bin" ]]; then
        return 0
    fi
    local src
    for src in "$sidebar_dir"/*.c "$sidebar_dir"/sidebar.h "$waybar_dir"/Makefile; do
        if [[ -e "$src" && "$src" -nt "$sidebar_bin" ]]; then
            return 0
        fi
    done
    return 1
}

if check_need_build; then
    missing=()
    for tool in make gcc pkg-config; do
        if ! command -v "$tool" >/dev/null 2>&1; then
            missing+=("$tool")
        fi
    done

    for lib in gtk4 gtk4-layer-shell-0 libpulse libcurl gio-2.0 gio-unix-2.0; do
        if command -v pkg-config >/dev/null 2>&1 && ! pkg-config --exists "$lib"; then
            missing+=("pkg:$lib")
        fi
    done

    if (( ${#missing[@]} > 0 )); then
        msg="Cannot build waybar-sidebar. Missing: ${missing[*]}"
        printf '%s\n' "$msg" >&2
        if command -v notify-send >/dev/null 2>&1; then
            notify-send -u critical "Waybar Sidebar" "$msg"
        fi
        exit 1
    fi

    lock_dir="${XDG_RUNTIME_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}}"
    if ! mkdir -p "$lock_dir"; then
        printf 'Failed to create lock directory %s\n' "$lock_dir" >&2
        exit 1
    fi
    lock_file="$lock_dir/waybar-sidebar-build.lock"
    exec 9>"$lock_file"
    if command -v flock >/dev/null 2>&1; then
        flock 9
    fi
    if check_need_build; then
        if ! make -C "$sidebar_dir"; then
            exec 9>&-
            printf 'Failed to build %s\n' "$sidebar_bin" >&2
            exit 1
        fi
    fi
    exec 9>&-
fi

nohup "$sidebar_bin" --toggle >/dev/null 2>&1 &
