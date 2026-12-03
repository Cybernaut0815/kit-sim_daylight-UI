#!/bin/bash
# Linux run-time check of daylight_server without a GPU or a browser: the token gate, --files-root and the browser
# layer (the hidden instance in its watched process group, the PDF print, SIGTERM) against a fake browser.
# usage: bash test/linux-smoke.sh build/RelWithDebInfo/daylight_server      One PASS / FAIL line per check; exit 1 on a FAIL.
S=$(realpath "$1") || exit 2
D=$(mktemp -d); PORT=${2:-18080}; TOK=tok-0123456789abcdef
mkdir -p $D/files/sub $D/web $D/outside
echo '<html>app</html>' > $D/web/index.html
echo inside > $D/files/a.obj; echo secret > $D/outside/b.obj; ln -s $D/outside/b.obj $D/files/link.obj
cat > $D/fake.sh <<'EOF'
#!/bin/bash
# a fake browser: logs its arguments; prints a PDF when asked; else stays, with a child, like Chrome and its helpers
D=$(dirname "$0")
echo "$$ $*" >> $D/fake.log
echo "fake browser message" >&2
for a in "$@"; do
  case "$a" in --print-to-pdf=*) printf '%%PDF-1.4\n%%%%EOF\n' > "${a#--print-to-pdf=}"; exit 0;; esac
done
sleep 1000 &
echo "$$ $!" > $D/fake.pids
wait
EOF
chmod +x $D/fake.sh

BAD=0
ok() { if [ "$2" = "$3" ]; then echo "PASS $1 ($2)"; else echo "FAIL $1: got $2, want $3"; BAD=1; fi; }
code() { curl -s -o /dev/null -w '%{http_code}' --max-time 60 "$@"; }
start() {
  DAYLIGHT_MCP_TOKEN=$TOK $S --port $PORT --cache $D/cache --files-root $D/files --web $D/web --mcp --browser $D/fake.sh >> $D/server.log 2>&1 &
  SERVER=$!
  for i in $(seq 50); do curl -s -o /dev/null http://127.0.0.1:$PORT/health && break; sleep 0.1; done
}
start
echo "health: $(curl -s http://127.0.0.1:$PORT/health | head -c 400)"
L=http://127.0.0.1:$PORT
ok "files inside root" $(code "$L/files?path=$D/files/a.obj") 200
ok "files outside root" $(code "$L/files?path=$D/outside/b.obj") 403
ok "files .. out of root" $(code "$L/files?path=$D/files/sub/../../outside/b.obj") 403
ok "files link out of root" $(code "$L/files?path=$D/files/link.obj") 403
ok "files relative path" $(code "$L/files?path=files/a.obj") 400
ok "files //host path" $(code "$L/files?path=//host/share/a.obj") 400

INIT='{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"1"}}}'
J='Content-Type: application/json'
ok "mcp initialize, this machine, no token" $(code -X POST -H "$J" -d "$INIT" $L/mcp) 200
# another address of this machine: not loopback for the server, so the token decides
IP=$(hostname -I | tr ' ' '\n' | grep -v '^127\.' | grep -E '^[0-9]+\.' | head -1)
if [ -z "$IP" ]; then echo "SKIP remote checks: no non-loopback address"; else
  R=http://$IP:$PORT
  ok "remote health" $(code $R/health) 200
  ok "remote mcp, no token" $(code -X POST -H "$J" -d "$INIT" $R/mcp) 403
  ok "remote mcp, wrong token" $(code -X POST -H "$J" -H "Authorization: Bearer ${TOK}x" -d "$INIT" $R/mcp) 403
  ok "remote mcp, token of another length" $(code -X POST -H "$J" -H "Authorization: Bearer tok" -d "$INIT" $R/mcp) 403
  ok "remote mcp, token" $(code -X POST -H "$J" -H "Authorization: Bearer $TOK" -d "$INIT" $R/mcp) 200
  ok "remote mcp GET, token (no event stream)" $(code -H "Authorization: Bearer $TOK" $R/mcp) 405
  ok "remote mcp GET, no token" $(code $R/mcp) 403
  ok "remote reports, token" $(code -H "Authorization: Bearer $TOK" $R/reports) 200
  ok "remote reports, no token" $(code $R/reports) 403
  ok "remote bridge, token" $(code -H "Authorization: Bearer $TOK" "$R/bridge/next?tab=x") 403
  ok "remote files, token" $(code -H "Authorization: Bearer $TOK" "$R/files?path=$D/files/a.obj") 403
  ok "remote session, token" $(code -X PUT -H "$J" -H "Authorization: Bearer $TOK" -d '{}' $R/session) 403
  ok "remote report PUT, token" $(code -X PUT -H "$J" -H "Authorization: Bearer $TOK" -d '{}' $R/reports/x) 403
  ok "remote pdf POST, token" $(code -X POST -H "Authorization: Bearer $TOK" -d '<p>x</p>' $R/reports/x/pdf) 403
fi

# the hidden instance: a tools/call with no tab open starts the browser (5 s grace first), which never polls
# a lock as a browser killed in another container leaves it (Chrome: a link named host-pid)
mkdir -p $D/cache/agent-profile; ln -s otherhost-123 $D/cache/agent-profile/SingletonLock
CALL='{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"app_state","arguments":{}}}'
curl -s --max-time 60 -X POST -H "$J" -d "$CALL" $L/mcp > $D/call.json &
CURL=$!
for i in $(seq 100); do [ -f $D/fake.pids ] && break; sleep 0.1; done
sleep 0.3
read FAKE CHILD < $D/fake.pids
echo "fake browser args: $(tail -1 $D/fake.log | cut -c1-300)"
ok "hidden instance runs" "$(kill -0 $FAKE 2>/dev/null && kill -0 $CHILD 2>/dev/null && echo yes)" yes
ok "stale profile lock removed" "$([ -L $D/cache/agent-profile/SingletonLock ] && echo left || echo gone)" gone
ok "browser messages kept" "$(cat $D/cache/agent-profile.log 2>/dev/null)" "fake browser message"
WATCHER=$(ps -o ppid= -p $FAKE | tr -d ' ')
ok "watcher is the server's child" "$(ps -o ppid= -p $WATCHER | tr -d ' ')" $SERVER
ok "browser in the watcher's process group" "$(ps -o pgid= -p $FAKE | tr -d ' ') $(ps -o pgid= -p $CHILD | tr -d ' ')" "$WATCHER $WATCHER"
ok "server keeps its own group" "$([ "$(ps -o pgid= -p $SERVER | tr -d ' ')" != "$WATCHER" ] && echo yes)" yes
# the server dies hard: the watcher ends the group
kill -9 $SERVER; sleep 0.6
ok "browser gone after kill -9 of the server" "$(kill -0 $FAKE 2>/dev/null || kill -0 $CHILD 2>/dev/null || kill -0 $WATCHER 2>/dev/null; echo $?)" 1
wait $CURL 2>/dev/null

# again; the app picks the session up (DELETE /session): stop_hidden ends the group and reaps the watcher
rm -f $D/fake.pids; start
curl -s --max-time 60 -X POST -H "$J" -d "$CALL" $L/mcp > $D/call2.json &
CURL=$!
for i in $(seq 100); do [ -f $D/fake.pids ] && break; sleep 0.1; done
sleep 0.3
read FAKE CHILD < $D/fake.pids
ok "hidden instance runs again" "$(kill -0 $FAKE 2>/dev/null && echo yes)" yes
ok "DELETE /session" $(code -X DELETE $L/session) 204
sleep 0.3
ok "browser gone after DELETE /session" "$(kill -0 $FAKE 2>/dev/null || kill -0 $CHILD 2>/dev/null; echo $?)" 1
ok "no zombie under the server" "$(ps -o stat= --ppid $SERVER | grep -c Z)" 0
wait $CURL 2>/dev/null
echo "tools/call answer: $(head -c 260 $D/call2.json)"

# a browser that ends by itself is seen (alive: waitid WNOWAIT) and the next call starts a new one
rm -f $D/fake.pids
curl -s --max-time 60 -X POST -H "$J" -d "$CALL" $L/mcp > /dev/null &
CURL=$!
for i in $(seq 100); do [ -f $D/fake.pids ] && break; sleep 0.1; done
sleep 0.3; read FAKE CHILD < $D/fake.pids; kill -9 $FAKE $CHILD; rm -f $D/fake.pids
wait $CURL 2>/dev/null
curl -s --max-time 60 -X POST -H "$J" -d "$CALL" $L/mcp > /dev/null &
CURL=$!
for i in $(seq 100); do [ -f $D/fake.pids ] && break; sleep 0.1; done
ok "a new hidden instance after the old one died" "$([ -f $D/fake.pids ] && echo yes)" yes

# PDF: the browser's exit code and file
ok "report PUT" $(code -X PUT -H "$J" -d '{"title":"t"}' $L/reports/r1) 204
ok "report PDF" $(code -X POST -H 'Content-Type: text/html' -d '<p>report</p>' $L/reports/r1/pdf) 200
echo "pdf browser args: $(grep print-to-pdf $D/fake.log | tail -1 | cut -c1-330)"
ok "report PDF download" $(code $L/reports/r1/pdf) 200
# SIGTERM: the handler ends the server at once, the watcher ends the browser
T0=$(date +%s%N); kill -TERM $SERVER; wait $SERVER 2>/dev/null; T1=$(date +%s%N)
ok "SIGTERM ends the server within 1 s" "$([ $(( (T1 - T0) / 1000000 )) -lt 1000 ] && echo yes)" yes
sleep 0.6
read FAKE CHILD < $D/fake.pids
ok "nothing left running" "$(kill -0 $FAKE 2>/dev/null || kill -0 $CHILD 2>/dev/null; echo $?)" 1
wait $CURL 2>/dev/null
[ $BAD = 0 ] && rm -rf $D || echo "kept: $D"
exit $BAD
