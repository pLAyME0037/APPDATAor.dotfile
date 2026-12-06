#!/usr/bin/env bash

set -u

sidebar_dir="$HOME/.config/waybar/sidebar"
sidebar_bin="$HOME/.config/waybar/bin/waybar-sidebar"

if [[ ! -x "$sidebar_bin" ]]; then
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

    lock_dir="${XDG_RUNTIME_DIR:-/tmp}/waybar-sidebar-build.lock"
    while ! mkdir "$lock_dir" 2>/dev/null; do
        if [[ -x "$sidebar_bin" ]]; then
            break
        fi
        sleep 0.1
    done

    if [[ ! -x "$sidebar_bin" ]]; then
        trap 'rmdir "$lock_dir" 2>/dev/null || true' EXIT
        if ! make -C "$sidebar_dir"; then
            printf 'Failed to build %s\n' "$sidebar_bin" >&2
            exit 1
        fi
        rmdir "$lock_dir" 2>/dev/null || true
        trap - EXIT
    fi
fi

nohup "$sidebar_bin" --toggle >/dev/null 2>&1 &
