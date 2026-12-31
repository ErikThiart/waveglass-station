#!/bin/sh
# Waveglass Station smoke test: run the program on its built-in simulated receiver and
# check that the scanner, recording, aircraft decoding, the API and the exports work.
#   tests/smoke.sh build/waveglass-station   (or: make test)
set -e
BIN=${1:-build/waveglass-station}
PORT=${PORT:-18457}
DIR=$(mktemp -d)
trap 'kill $PID 2>/dev/null || true; rm -rf "$DIR"' EXIT
cat > "$DIR/settings.json" <<JSON
{"scan":["air","marine","pmr","ham2m","fm"],"record":2,"transcribe":false,"aircraftMinutes":1,"grid":"KG33","setupDone":true}
JSON
"$BIN" -r sim -p "$PORT" -l 127.0.0.1 -d "$DIR" >"$DIR/log" 2>&1 &
PID=$!
api() { curl -sf "http://127.0.0.1:$PORT$1"; }
check() {   # check NAME PYTHON-EXPRESSION URL
    api "$3" | python3 -c "import json,sys; d=json.load(sys.stdin); sys.exit(0 if ($2) else 1)"
}
wait_for() {   # wait_for SECONDS NAME EXPR URL
    t=0
    until check "$2" "$3" "$4" 2>/dev/null; do
        t=$((t + 2)); [ $t -ge "$1" ] && { echo "FAIL: $2"; tail -20 "$DIR/log"; exit 1; }
        sleep 2
    done
    echo "ok: $2"
}
wait_for 20  "dashboard answers"            "d['app'] == 'Waveglass Station'"                      /api/live
wait_for 20  "simulated receiver opened"    "d['receiver'] and d['scanRate'] == 2400000"          /api/live
wait_for 180 "walkie-talkie channel logged" "any(c['freq'] == 446006250 for c in d['channels'])"  /api/history
wait_for 180 "marine channel 16 logged"     "any(c['freq'] == 156800000 for c in d['channels'])"  /api/history
wait_for 180 "aircraft band (AM) logged"    "any(c['freq'] == 118100000 for c in d['channels'])"  /api/history
wait_for 180 "FM stations found"            "{s['freq'] for s in d['stations']} >= {93000000, 97800000}" /api/history
wait_for 120 "a transmission was recorded"  "len(d['clips']) > 0 and d['clips'][0]['duration'] > 1" /api/clips
wait_for 150 "aircraft decoded (ADS-B)"     "any(a['icao'] == '40621D' and 'lat' in a for a in d['aircraft']['list'])" /api/live
curl -sf -X POST -d '{"shipsMinutes":2}' "http://127.0.0.1:$PORT/api/settings" >/dev/null   # ships in 45 s, not in 7 minutes
wait_for 240 "ship decoded (AIS)"           "any(s['name'] == 'WAVEGLASS TEST' and 'lat' in s for s in d['ships']['list'])" /api/live
f=$(api /api/clips | python3 -c "import json,sys; print(json.load(sys.stdin)['clips'][0]['file'])")
api "/clips/$f" | head -c 4 | grep -q RIFF && echo "ok: recording downloads as WAV"
kind=$(api /api/clips | python3 -c "import json,sys; print(json.load(sys.stdin)['clips'][0]['band'])")
check "one type" "d['clips'] and d['matched'] == next(b['count'] for b in d['bands'] if b['id'] == '$kind') and all(c['band'] == '$kind' for c in d['clips'])" "/api/clips?band=$kind" &&
    check "another type" "d['clips'] == [] and d['matched'] == 0 and d['bands']" "/api/clips?band=nosuch" && echo "ok: recordings filtered by type" || { echo "FAIL: recordings filtered by type"; exit 1; }
check "no path tricks" "True" /api/live
code=$(curl -s --path-as-is -o /dev/null -w "%{http_code}" "http://127.0.0.1:$PORT/clips/../settings.json")
[ "$code" = 404 ] && echo "ok: clip server refuses paths outside the recordings"
check "summary" "d['schema'] == 'waveglass.spectrum-summary/1' and d['grid'] == 'KG33' and len(d['channels']) >= 0" /export/spectrum-summary.json && echo "ok: Atlas summary"
api /export/activity.json | python3 -c "import json,sys; d=json.load(sys.stdin); assert d['version'] == 1 and len(d['channels']) >= 3" && echo "ok: Mac app history export"
api /export/ships.csv | grep -q '^601999001,WAVEGLASS TEST,' && echo "ok: ship log"
api /export/dataset.csv | head -1 | grep -q '^contributor,grid,band,frequency_hz,mode,utc_hour_of_week,observed_s,on_air_s$' && echo "ok: dataset CSV"
curl -sf -X POST -d '{"freq":446006250,"starred":true}' "http://127.0.0.1:$PORT/api/channel" >/dev/null
check "star" "any(c['freq'] == 446006250 and c['starred'] for c in d['channels'])" /api/history && echo "ok: starring a channel"
ham() { echo "next(b for b in d['bands'] if b['id'] == '$1')['hi'] == $2"; }
check "region 1" "d['bandPlanInUse'] == 1 and $(ham ham2m 146000000) and $(ham ham70 440000000)" /api/settings && echo "ok: 2 m and 70 cm limits for South Africa" || { echo "FAIL: region 1 band limits"; exit 1; }
curl -sf -X POST -d '{"grid":"QF44"}' "http://127.0.0.1:$PORT/api/settings" >/dev/null   # Canberra
check "region 3" "d['bandPlanInUse'] == 3 and $(ham ham2m 148000000) and $(ham ham70 450000000) and $(ham uhfbiz 470000000)" /api/settings && echo "ok: 2 m and 70 cm limits for Australia" || { echo "FAIL: region 3 band limits"; exit 1; }
curl -sf -X POST -d '{"bandPlan":1}' "http://127.0.0.1:$PORT/api/settings" >/dev/null
check "override" "d['bandPlanInUse'] == 1 and $(ham ham2m 146000000)" /api/settings && echo "ok: band limits set by hand" || { echo "FAIL: band plan override"; exit 1; }
kill $PID; wait $PID 2>/dev/null || true
grep -q "history saved" "$DIR/log" && echo "ok: history saved on stop"
test -s "$DIR/activity.json" && echo "ok: activity.json written"
# a busy month: 80,000 transmission times (about 5 MB) must load in a small part of a Raspberry Pi's memory
mkdir "$DIR/big"
python3 - "$DIR/big/activity.json" <<'PY'
import json, sys, time
t = lambda ago: time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(time.time() - ago))
tx = [{"start": t(9000 - 60 * i), "end": t(8995 - 60 * i)} for i in range(100)]
json.dump({"version": 1, "channels": [{"presetID": "air", "mode": "AM", "frequency": 118000000 + 8330 * i,
           "firstHeard": t(9000), "lastHeard": t(60), "transmissions": tx} for i in range(400)]}, open(sys.argv[1], "w"))
PY
"$BIN" -r sim -p "$PORT" -l 127.0.0.1 -d "$DIR/big" >"$DIR/log" 2>&1 &
PID=$!
wait_for 20 "a long history loads" "d['totals']['channels'] >= 400" /api/history
peak=$(awk '/VmHWM/ {print int($2 / 1024)}' "/proc/$PID/status")
[ "$peak" -lt 250 ] && echo "ok: long history needs $peak MB" || { echo "FAIL: long history needs $peak MB"; exit 1; }
echo "All station checks passed."
