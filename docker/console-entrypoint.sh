#!/bin/sh
set -eu

# A dangling link becomes usable if the host adds the device directory later.
for directory in snd dri; do
  if [ ! -e "/dev/$directory" ] && [ ! -L "/dev/$directory" ]; then
    ln -s "/dev/console-host/$directory" "/dev/$directory"
  fi
done

# Collect existing device groups and the standard groups for hotplugged devices.
device_groups=$(
  if [ -f /run/console-host-group ]; then
    awk -F: '$1 ~ /^(audio|render|video)$/ { print $3 }' /run/console-host-group
  fi
  for device in /dev/console-host/video* /dev/console-host/snd/* /dev/console-host/dri/* \
      /dev/video* /dev/snd/* /dev/dri/*; do
    if [ -c "$device" ]; then
      stat -Lc '%g' -- "$device" 2>/dev/null || :
    fi
  done
)
groups=$(printf '%s\n' "$device_groups" | awk '/^[0-9]+$/ && $0 > 0 { print $0 + 0 }' | sort -nu | paste -sd,)
if [ -n "$groups" ]; then
  groups_option="--groups=$groups"
else
  groups_option=--clear-groups
fi

exec setpriv --reuid=lizard --regid=lizard "$groups_option" --bounding-set=-all --inh-caps=-all \
  --ambient-caps=-all --no-new-privs /usr/bin/sunshine "$@"
