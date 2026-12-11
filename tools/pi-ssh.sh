#!/bin/bash
# ssh to the syslog Pi. Host and key live in the gitignored .claude/pi.local:
#   PI_SSH=user@host
#   PI_KEY=/path/to/private/key
# Usage: ./tools/pi-ssh.sh 'tail -200 /var/log/ratgdo.log'
here="$(cd "$(dirname "$0")/.." && pwd)"
conf="$here/.claude/pi.local"
[ -f "$conf" ] || { echo "missing $conf (PI_SSH=user@host, PI_KEY=/path/to/key)" >&2; exit 2; }
. "$conf"
exec ssh -i "$PI_KEY" -o ConnectTimeout=10 "$PI_SSH" "$@"
