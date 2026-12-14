#!/usr/bin/env bash
# Black-box API test against a built image: ./app/test/api.sh docker-workshop:optimised
# Runs the same checks against any variant, so starter and optimised must behave alike.
set -euo pipefail
image=${1:?usage: $0 <image>}
port=${PORT:-3077} name=api-test-$$ dir=$(mktemp -d) fails=0
cleanup() { docker rm -f "$name" >/dev/null 2>&1 || true; rm -rf "$dir"; }
trap cleanup EXIT
chmod 777 "$dir"
docker run -d --name "$name" -u "$(id -u):$(id -g)" -v "$dir:/app/data" -p "127.0.0.1:$port:3000" "$image" >/dev/null
base=http://127.0.0.1:$port
for _ in $(seq 100); do curl -sf "$base/health" >/dev/null && break; sleep 0.1; done

# req <expected status> <expected body (or "*")> <curl args...>
req() {
  local want=$1 body=$2; shift 2
  local out code
  out=$(curl -s -w '\n%{http_code}' "$@")
  code=${out##*$'\n'} out=${out%$'\n'*}
  if [[ $code != "$want" || ( $body != "*" && $out != "$body" ) ]]; then
    echo "FAIL: curl $* -> $code $out (want $want $body)"; fails=$((fails + 1))
  fi
  last=$out
}
post() { req "$1" "$2" -X POST "$base/items" -H 'Content-Type: application/json' --data-binary "$3"; }
NAME='{"error":"name must be a non-empty string of at most 200 characters"}'
JSONERR='{"error":"Invalid JSON request body"}'
E500='{"error":"Internal server error"}'
long() { printf "%${1}s" | sed "s/ /$2/g"; }

req 200 '{"status":"ok","message":"Hello from the unoptimized starter!"}' "$base/health"
req 200 '[]' "$base/items"
req 200 '[]' "$base/ITEMS/?x=1"
post 400 "$NAME" '{"name":" "}'
post 400 "$NAME" '{"name":42}'
post 400 "$NAME" "{\"name\":\"$(long 201 a)\"}"
post 400 "$NAME" "{\"name\":\"$(long 101 😀)\"}"
post 400 "$NAME" '{}'
post 400 "$NAME" ''
post 400 "$NAME" '[]'
post 400 "$JSONERR" '"just a string"'
post 400 "$JSONERR" '{'
post 400 "$JSONERR" '{"name":"x",}'
post 413 "$JSONERR" "{\"name\":\"$(long 11000 a)\"}"
req 400 "$NAME" -X POST "$base/items" -d 'name=x'
req 400 "$JSONERR" "$base/health" -H 'Content-Type: application/json' -d '{'

post 201 '*' '{"name":"  Workshop item  "}'
first=$last
[[ $first =~ ^\{\"id\":\"[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}\",\"name\":\"Workshop\ item\"\}$ ]] \
  || { echo "FAIL: bad item $first"; fails=$((fails + 1)); }
post 201 '*' "{\"name\":\"\\u00a0 h\\u00e9llo \\\"q\\\" \\ud83d\\ude00\\t\\u0001 \\u3000\",\"name\":\"$(long 100 😀)\",\"extra\":1}"
second=$last
[[ $second == *'"name":"'"$(long 100 😀)"'"}' ]] || { echo "FAIL: duplicate key $second"; fails=$((fails + 1)); }
req 201 '*' -X POST "$base/items" -H 'Content-Type: application/json; charset=UTF-8' -H 'Transfer-Encoding: chunked' \
  --data-binary '{"name":"chunked \u00e9\ud800"}'
third=$last
[[ $third == *'"name":"chunked é\ud800"}' ]] || { echo "FAIL: chunked/escape $third"; fails=$((fails + 1)); }
req 200 "[$first,$second,$third]" "$base/items"
expected=$(printf '%s' "[$first,$second,$third]" | python3 -c 'import json,sys; print(json.dumps(json.load(sys.stdin), indent=2, ensure_ascii=False))' 2>/dev/null || true)
[[ -z $expected || $(cat "$dir/items.json") == "$expected" ]] || { echo "FAIL: items.json format"; cat "$dir/items.json"; fails=$((fails + 1)); }

printf '[{"name":"n","id":"i","2":true,"1":[1e21,1e-7,0.1,-0,100,1.5e300,{}],"x":null}]' > "$dir/items.json"
req 200 '[{"1":[1e+21,1e-7,0.1,0,100,1.5e+300,{}],"2":true,"name":"n","id":"i","x":null}]' "$base/items"
echo corrupt > "$dir/items.json"
req 500 "$E500" "$base/items"
post 500 "$E500" '{"name":"Must not overwrite"}'
[[ $(cat "$dir/items.json") == corrupt ]] || { echo "FAIL: corrupt file overwritten"; fails=$((fails + 1)); }
printf '[{"id":"a"}]' > "$dir/items.json"
req 500 "$E500" "$base/items"

start=$(date +%s)
docker stop "$name" >/dev/null
(( $(date +%s) - start < 5 )) || { echo "FAIL: slow shutdown"; fails=$((fails + 1)); }

(( fails == 0 )) && echo "PASS: $image" || { echo "$fails failure(s): $image"; exit 1; }
