#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# One-shot on the tablet as the desktop user, not a login hook. Never quit apps,
# edit login items or disable window restore. loginwindow may regenerate its list.
set -eu
umask 077
fail() { printf '%s\n' "$*" >&2; exit 1; }
mode=${1:---preview}
case "$mode" in
    --preview|--apply) [ "$#" -le 1 ] || fail 'unexpected arguments' ;;
    --restore) [ "$#" = 2 ] || fail 'supply the backup name from --apply' ;;
    *) fail 'usage: sh trim-iceland-relaunch.sh [--preview | --apply | --restore BACKUP_NAME]' ;;
esac
[ "$(id -u)" != 0 ] || fail 'run as the desktop user, not root'
cd "${HOME:?}/Library/Group Containers/group.com.apple.loginwindow.persistent-apps" || exit 1
file=persistantApps
owned() { [ ! -L "$1" ] && [ -f "$1" ] && [ -O "$1" ] && [ "$(stat -f %l "$1")" = 1 ]; }
owned "$file" || fail 'expected a regular user-owned restore list'
count() {
    plutil -lint "$1" >/dev/null || return 1
    [ "$(plutil -type PersistentApps "$1")" = array ] || return 1
    plutil -extract PersistentApps raw "$1"
}
work=$(mktemp -d .iceland-relaunch.XXXXXXXX)
trap 'rm -f "$work/before" "$work/next"; rmdir "$work"' EXIT
trap 'exit 1' INT TERM HUP
cp -p "$file" "$work/before"
before=$(count "$work/before") || fail 'unrecognized restore list'
[ "$before" -le 256 ] || fail 'unexpected list size'
if [ "$mode" = --restore ]; then
    case "$2" in iceland-backup.????????) ;; *) fail 'invalid backup name' ;; esac
    case "$2" in *[!a-zA-Z0-9.-]*) fail 'invalid backup name' ;; esac
    owned "$2" || fail 'invalid backup'
    cp "$2" "$work/next"
else
    cp "$work/before" "$work/next"
    i=$before
    while [ "$i" -gt 0 ]; do
        i=$((i-1))
        id=$(plutil -extract "PersistentApps.$i.BundleID" raw "$work/before" 2>/dev/null) || continue
        case "$id" in
            com.microsoft.edgemac|com.deepseek.dsh|com.netease.163music|\
            com.apple.mobilephone|com.apple.facetime|com.apple.textedit|com.apple.calculator|\
            com.apple.ical|com.apple.games|com.apple.addressbook|com.apple.screencontinuity|\
            com.apple.safari|com.apple.maps|com.apple.notes|com.apple.systempreferences|\
            com.apple.tv|com.apple.music)
                plutil -remove "PersistentApps.$i" "$work/next"
                printf 'omit %s\n' "$id" ;;
        esac
    done
fi
after=$(count "$work/next") || fail 'invalid result'
printf '%s: %s -> %s\n' "$mode" "$before" "$after"
[ "$mode" != --preview ] || exit 0
if cmp -s "$work/before" "$work/next"; then exit 0; fi
backup=$(mktemp iceland-backup.XXXXXXXX)
cat "$work/before" > "$backup"
cmp -s "$work/before" "$backup" || fail 'backup verification failed'
printf 'backup=%s\n' "$backup"
chmod "$(stat -f %Lp "$file")" "$work/next"
owned "$file" && cmp -s "$work/before" "$file" || fail 'list changed; retry when idle'
mv -f "$work/next" "$file"
