#!/bin/sh
# A dimmer in Home Assistant, for lighting the camera's scene in a test:
#   officelight.sh on [1-255] | off | state
# ../../deploy/officelight.conf (not in git) says which light and where:
#   HA_SSH         host to run curl on over ssh; the token stays there
#   HA_URL         Home Assistant's address as seen from that host
#   HA_TOKEN_FILE  JSON file on that host with an access token
#   HA_TOKEN_KEY   the token's key in it, dots between levels
#   ENTITY         the light
CONF=$(dirname "$0")/../../deploy/officelight.conf
[ -f "$CONF" ] || { echo "no $CONF; see the comment in $0" >&2; exit 1; }
. "$CONF"
case "$1" in
on) CALL="light/turn_on"; DATA="{\"entity_id\":\"$ENTITY\"${2:+,\"brightness\":$2}}" ;;
off) CALL="light/turn_off"; DATA="{\"entity_id\":\"$ENTITY\"}" ;;
state) CALL= ;;
*) echo "usage: $0 on [1-255] | off | state" >&2; exit 2 ;;
esac
ssh "$HA_SSH" "T=\$(python3 -c 'import functools,json;print(functools.reduce(lambda d,k:d[k],\"$HA_TOKEN_KEY\".split(\".\"),json.load(open(\"$HA_TOKEN_FILE\"))))') || exit 1
[ -z '$CALL' ] || curl -s -o /dev/null -X POST -H \"Authorization: Bearer \$T\" -H 'Content-Type: application/json' -d '$DATA' $HA_URL/api/services/$CALL
sleep 1
curl -s -H \"Authorization: Bearer \$T\" $HA_URL/api/states/$ENTITY | python3 -c 'import json,sys; s=json.load(sys.stdin); print(s[\"state\"], s[\"attributes\"].get(\"brightness\"))'"
