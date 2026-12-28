#!/bin/sh
# HobbyOS uname wrapper for Linux-ABI (Debian) shells.
#
# The HobbyOS kernel's uname(2) returns sysname "HobbyOS", but GNU coreutils'
# `uname -o` (and therefore the last field of `uname -a`) prints the
# compile-time string "GNU/Linux".  Normalize that field to "HobbyOS" so every
# uname surface reports the OS name consistently.  Native HobbyOS shells
# resolve /UNAME.BIN first; this wrapper covers PATH lookups from bash/dash.
out=$(/usr/bin/uname "$@") || exit $?
case "$out" in
  *GNU/Linux) out="${out%GNU/Linux}HobbyOS" ;;
esac
printf '%s\n' "$out"
