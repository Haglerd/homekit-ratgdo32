#!/bin/bash
# Fails if a tracked file contains a private detail: a Tailscale/CGNAT or
# non-example LAN address, a user@address login, an SSH key path, a home-folder
# path or a personal email address. Real values belong in the gitignored
# .claude/pi.local. Run from the repo root; used by CI.
set -u
pat='(^|[^0-9.])100\.(6[4-9]|[7-9][0-9]|1[01][0-9]|12[0-7])\.[0-9]{1,3}\.[0-9]{1,3}([^0-9]|$)'
pat="$pat"'|(^|[^0-9.])10\.[0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,3}([^0-9]|$)'
pat="$pat"'|(^|[^0-9.])172\.(1[6-9]|2[0-9]|3[01])\.[0-9]{1,3}\.[0-9]{1,3}([^0-9]|$)'
pat="$pat"'|[A-Za-z0-9._-]+@[0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,3}'
pat="$pat"'|\.ssh/[A-Za-z0-9_-]+'
pat="$pat"'|Users[\\/]+[A-Za-z0-9._-]+[\\/]'
pat="$pat"'|/home/[a-z][a-z0-9_-]*/'
pat="$pat"'|[A-Za-z0-9._%+-]+@(gmail|outlook|hotmail|yahoo|icloud|proton|protonmail)\.[a-z.]+'
# Generic values that are allowed: CI runner home, documentation placeholders.
allow='/home/runner/|/home/<user>|/home/pi/|Users[\\/]+<user>|Users[\\/]+(runneradmin|Public)[\\/]|\.ssh/(config|known_hosts|authorized_keys|id_[a-z0-9]+)([^A-Za-z0-9_-]|$)'
hits=$(git grep -nIE "$pat" -- . ':!tools/check-private-details.sh' ':!docs/firmware' 2>/dev/null | grep -vE "$allow" || true)
if [ -f .private-details-allow ]; then
  hits=$(printf '%s\n' "$hits" | grep -vEf .private-details-allow || true)
fi
if [ -n "$hits" ]; then
  echo "Private details found in tracked files (move them to .claude/pi.local):"
  printf '%s\n' "$hits" | cut -c1-200
  exit 1
fi
echo "check-private-details: clean"
