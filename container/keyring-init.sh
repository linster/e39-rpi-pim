#!/bin/sh
# Creates the password store's keyring if there's none yet: an unencrypted
# gnome-keyring "login" keyring in $XDG_DATA_HOME/keyrings, the default
# collection. Unencrypted because nobody is there to type a password when
# the car starts; it's protected like the rest of the data volume (README
# "Password store"). gnome-keyring-daemon is started by D-Bus activation
# when QtKeychain first asks for it, and finds the keyring unlocked.
set -eu

dir="${XDG_DATA_HOME:-$HOME/.local/share}/keyrings"
mkdir -p "$dir"
chmod 700 "$dir"
if [ ! -e "$dir/login.keyring" ]; then
    cat > "$dir/login.keyring" <<KEYRING
[keyring]
display-name=login
ctime=0
mtime=0
lock-on-idle=false
lock-after=false
KEYRING
    chmod 600 "$dir/login.keyring"
fi
[ -e "$dir/default" ] || echo login > "$dir/default"
