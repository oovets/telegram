#!/bin/bash
set -eu
cd "$HOME/tdesktop-mac"
name=$1
shift
[ ! -e logs/"$name".log ] || exit 2
nohup caffeinate -i bash -c '"$@"; echo $? > "logs/$0.result"' "$name" "$@" </dev/null > "logs/$name.log" 2>&1 &
echo "$name $!"
