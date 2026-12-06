#!/usr/bin/env bash

set -u

missing=()
for cmd in rofi systemctl hyprctl uptime; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        missing+=("$cmd")
    fi
done

if (( ${#missing[@]} > 0 )); then
    printf 'Missing required commands: %s\n' "${missing[*]}" >&2
    exit 1
fi

theme="$HOME/.config/rofi/themes/powermenu.rasi"
rofi_args=(-dmenu -p "")
if [[ -r "$theme" ]]; then
    rofi_args+=(-theme "$theme")
else
    printf 'Warning: rofi theme not found: %s\n' "$theme" >&2
fi

confirm_action() {
    local action_label="$1"
    local yes='󰄬 Confirm'
    local no='󰅖 Cancel'
    local reply
    local rc

    reply=$(printf '%s\n%s\n' "$yes" "$no" | rofi "${rofi_args[@]}" -i -mesg "Confirm $action_label?")
    rc=$?
    if (( rc == 0 )) && [[ "$reply" == "$yes" ]]; then
        return 0
    fi
    return 1
}

uptime_str="$(uptime -p 2>/dev/null || true)"
uptime_str="${uptime_str#up }"

shutdown='󰐥'
reboot='󰜉'
suspend=''
logout='󰍃'
cancel='󰅖'

chosen=$(printf '%s\n' "$shutdown" "$reboot" "$suspend" "$logout" "$cancel" | rofi "${rofi_args[@]}" -mesg "Uptime: $uptime_str")
rc=$?
if (( rc == 1 )); then
    exit 0
elif (( rc > 1 )); then
    printf 'rofi failed with exit code %d\n' "$rc" >&2
    exit "$rc"
fi

case "$chosen" in
"$shutdown")
    if confirm_action "power off"; then
        systemctl poweroff
    fi
    ;;
"$reboot")
    if confirm_action "reboot"; then
        systemctl reboot
    fi
    ;;
"$suspend")
    systemctl suspend
    ;;
"$logout")
    if confirm_action "logout"; then
        hyprctl dispatch exit
    fi
    ;;
""|"$cancel")
    exit 0
    ;;
*)
    exit 1
    ;;
esac
