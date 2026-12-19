#!/bin/sh
# macOS .pkg postinstall (MadsCore component). $2 is the install location:
# "/" for "all users" (/usr/local/bin is already in /etc/paths), or the
# user's home folder for "me only", whose ~/usr/local/bin is not on PATH.
[ "$2" = "/" ] && exit 0
home="${2%/}"
owner=$(stat -f %Su "$home")
line='export PATH="$HOME/usr/local/bin:$PATH" # added by the MADS installer'

add_path() {
  grep -qF "$line" "$1" 2>/dev/null && return
  printf '\n%s\n' "$line" >> "$1"
  chown "$owner" "$1" 2>/dev/null
}

add_path "$home/.zprofile" # zsh is the default login shell
[ -f "$home/.bash_profile" ] && add_path "$home/.bash_profile"
exit 0
