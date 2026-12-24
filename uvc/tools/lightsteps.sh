#!/bin/bash
# The office light through a list of levels, for replaying a dusk or a dawn
# after dark:
#   lightsteps.sh SECONDS LEVEL...    (LEVEL 1-255 or off)
# Prints each level with the epoch second it was set at, for reading the
# camera's log and the recording against.
cd "$(dirname "$0")" || exit 1
s=$1; shift
for l in "$@"; do
  if [ "$l" = off ]; then r=$(./officelight.sh off); else r=$(./officelight.sh on "$l"); fi
  echo "light $l at $(date +%s) ($r)"
  sleep "$s"
done
