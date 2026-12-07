#!/bin/sh
# Waveglass Station with your own transcriber: the connect code, sending recordings, a
# Station with no whisper of its own, and the Mac app's transcripts API. A small Python
# stand-in plays the transcriber, so no model is needed.
#   tests/transcriber.sh build/waveglass-station
set -e
BIN=${1:-build/waveglass-station}
PORT=${PORT:-18458}
TPORT=${TPORT:-18459}
DIR=$(mktemp -d)
trap 'kill $PID $TPID 2>/dev/null || true; rm -r -f "$DIR"' EXIT
TOKEN=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef

# the stand-in: "speech" in a recording's name means words, anything else means hiss
cat > "$DIR/fake.py" <<'PY'
import json, sys
from http.server import BaseHTTPRequestHandler, HTTPServer
token = sys.argv[2]
class H(BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def answer(self, code, d):
        b = json.dumps(d).encode()
        self.send_response(code); self.send_header("Content-Length", str(len(b))); self.end_headers(); self.wfile.write(b)
    def ok(self):
        if self.headers.get("Authorization") != "Bearer " + token:
            self.answer(401, {"error": "unknown"}); return False
        return True
    def do_GET(self):
        if self.ok(): self.answer(200, {"model": "large-v3-turbo", "server": "testbox"})
    def do_POST(self):
        n = int(self.headers.get("Content-Length", 0)); body = self.rfile.read(n)
        if not self.ok(): return
        if body[:4] != b"RIFF": self.answer(415, {"error": "not a WAV"}); return
        speech = body[44:50] == b"speech"
        self.answer(200, {"text": "Globe 165, runway 01" if speech else "", "model": "large-v3-turbo", "server": "testbox", "language": self.headers.get("X-Language")})
HTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
PY
python3 "$DIR/fake.py" "$TPORT" "$TOKEN" &
TPID=$!

# two recordings waiting for a transcript: one with words, one with only hiss
mkdir -p "$DIR/clips/2026-12-06"
wav() { python3 -c "import struct,sys; d=sys.argv[2].encode().ljust(32000,b'\0'); sys.stdout.buffer.write(b'RIFF'+struct.pack('<I',36+len(d))+b'WAVEfmt '+struct.pack('<IHHIIHH',16,1,1,16000,32000,2,16)+b'data'+struct.pack('<I',len(d))+d)" "$1" "$2" > "$1"; }
wav "$DIR/clips/2026-12-06/100000-118100000.wav" speech
wav "$DIR/clips/2026-12-06/100100-118100000.wav" hiss
cat > "$DIR/clips.json" <<JSON
[{"file":"2026-12-06/100000-118100000.wav","start":1796600000,"duration":1,"frequency":118100000,"band":"air","mode":"AM","snr":20,"state":0},
 {"file":"2026-12-06/100100-118100000.wav","start":1796600060,"duration":1,"frequency":118100000,"band":"air","mode":"AM","snr":20,"state":0}]
JSON
cat > "$DIR/settings.json" <<JSON
{"scan":["air"],"record":0,"transcribe":true,"setupDone":true,"share":false}
JSON
# no whisper of its own: the transcriber does it all
PATH=/usr/bin:/bin "$BIN" -r sim -p "$PORT" -l 127.0.0.1 -d "$DIR" >"$DIR/log" 2>&1 &
PID=$!
B="http://127.0.0.1:$PORT"
sleep 2
post() { curl -s -X POST -d "$2" "$B$1"; }
fail() { echo "FAIL: $1"; tail -20 "$DIR/log"; exit 1; }

post /api/settings '{"transcriberCode":"http://203.0.113.9:8458#'$TOKEN'"}' | grep -q "only allowed" && echo "ok: plain http to the internet refused" || fail "plain http"
post /api/settings '{"transcriberCode":"https://x#123"}' | grep -q "isn't a connect code" && echo "ok: a broken code refused" || fail "broken code"
post /api/settings '{"transcriberCode":"http://127.0.0.1:'$TPORT'#'$TOKEN'","transcriberLanguage":"af"}' | grep -q '"ok"' && echo "ok: connect code saved" || fail "code"
post /api/transcriber-test '{}' | grep -q "large-v3-turbo on testbox" && echo "ok: test reaches the transcriber" || fail "test"

t=0
until curl -s "$B/api/clips" | python3 -c "import json,sys; c=json.load(sys.stdin)['clips']; sys.exit(0 if len(c)==1 and c[0]['text']=='Globe 165, runway 01' and c[0]['by']=='large-v3-turbo on testbox' else 1)"; do
    t=$((t + 1)); [ $t -ge 30 ] && fail "transcripts from the transcriber"; sleep 1
done
echo "ok: words kept, hiss removed, labelled with the model and server"

# the Mac app: pair, see what a bigger model could redo, send text back
CODE=$(post /api/remote/pair-start '{}' | python3 -c "import json,sys; print(json.load(sys.stdin)['pairing']['code'])")
KEY=$(post /api/remote/pair '{"code":"'$CODE'","client":"0b5c1f3e-1111-2222-3333-444455556666","name":"Test Mac"}' | python3 -c "import json,sys; print(json.load(sys.stdin)['token'])")
curl -s "$B/api/remote/transcripts/todo" | grep -q "isn't paired" && echo "ok: transcripts API needs the key" || fail "todo without key"
curl -s -H "Authorization: Bearer $KEY" "$B/api/remote/transcripts/todo" | python3 -c "import json,sys; sys.exit(0 if json.load(sys.stdin)['clips']==[] else 1)" \
    && echo "ok: nothing to redo once the large model has done it" || fail "todo"
curl -s -H "Authorization: Bearer $KEY" -X POST -d '{"file":"2026-12-06/100000-118100000.wav","text":"Globe one six five","model":"large-v3"}' "$B/api/remote/transcripts" | grep -q '"ok"' || fail "post text"
curl -s "$B/api/clips" | python3 -c "import json,sys; c=json.load(sys.stdin)['clips'][0]; sys.exit(0 if c['text']=='Globe one six five' and c['by']=='large-v3 on Test Mac' else 1)" \
    && echo "ok: the Mac's text replaces it" || fail "mac text"

post /api/settings '{"transcriberCode":""}' | grep -q '"ok"' && echo "ok: transcriber removed" || fail "remove"
echo "All transcriber checks passed."
