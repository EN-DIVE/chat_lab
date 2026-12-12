#!/usr/bin/env bash
# tests/http_api.sh —— 第二版 HTTP API 集成测试
# 启动 chat_web_server，用 curl 逐个接口验证：注册/登录/鉴权/在线/群聊/私聊/SSE/登出
#
# 用法：bash tests/http_api.sh <chat_web_server 路径> [端口]
set -u

SERVER=${1:?用法: bash tests/http_api.sh <chat_web_server 路径> [端口]}
PORT=${2:-18080}
BASE="http://127.0.0.1:$PORT"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"   # 仓库根目录，用来传静态目录

TMP=$(mktemp -d)
LOG=$(mktemp)
SPID=
PASS=0
FAIL=0

cleanup() {
    if [ -n "$SPID" ]; then
        kill "$SPID" 2>/dev/null
        wait "$SPID" 2>/dev/null
    fi
    rm -rf "$TMP" "$LOG"
}
trap cleanup EXIT

ok()  { PASS=$((PASS + 1)); printf '[PASS] %s\n' "$1"; }
bad() { FAIL=$((FAIL + 1)); printf '[FAIL] %s\n' "$1"; }

start_server() {
    : > "$LOG"
    "$SERVER" "$PORT" "$ROOT/web" > "$LOG" 2>&1 &
    SPID=$!
    for _ in $(seq 1 20); do
        if curl -s -o /dev/null "$BASE/"; then return 0; fi
        sleep 0.1
    done
    return 1
}

stop_server() {
    if [ -n "$SPID" ]; then
        kill "$SPID" 2>/dev/null
        wait "$SPID" 2>/dev/null || true
        SPID=
    fi
}

# 发请求：method path [json] [token]，响应体写到 $TMP/body，状态码输出到 stdout
http() {
    local method=$1 path=$2 body=${3:-} token=${4:-}
    local args=(-s -o "$TMP/body" -w "%{http_code}" -X "$method" "$BASE$path")
    if [ -n "$body" ]; then
        args+=(-H "Content-Type: application/json" -d "$body")
    fi
    if [ -n "$token" ]; then
        args+=(-H "Authorization: Bearer $token")
    fi
    curl "${args[@]}"
}

body() { cat "$TMP/body"; }

# 从 $TMP/body 取 JSON 字段
json_field() {
    python3 -c 'import sys,json;print(json.load(sys.stdin).get(sys.argv[1],""))' "$1" < "$TMP/body"
}

# 从 $TMP/body 取 token
json_token() {
    python3 -c 'import sys,json;print(json.load(sys.stdin).get("token",""))' < "$TMP/body"
}

# 用 SSE 拉 2 秒事件流，输出到 stdout（到时间被 timeout 杀掉，返回 124，这里吞掉）
sse_dump() {
    timeout 2 curl -sN "$BASE/api/events?after=0&token=$1" 2>/dev/null || true
}

start_server || { echo "服务端启动失败"; exit 1; }

# ---------- H01 静态首页 ----------
code=$(curl -s -o /dev/null -w "%{http_code}" "$BASE/")
if [ "$code" = "200" ]; then ok "H01 静态首页 200"; else bad "H01 静态首页：$code"; fi

# ---------- H02 注册 ----------
code=$(http POST /api/register '{"username":"alice","password":"123456"}')
if [ "$code" = "200" ] && [ "$(json_field username)" = "alice" ]; then
    ok "H02 注册 alice"
else
    bad "H02 注册：$code $(body)"
fi

# ---------- H03 重名 ----------
code=$(http POST /api/register '{"username":"alice","password":"x"}')
if [ "$code" = "409" ] && [ "$(json_field error)" != "" ]; then
    ok "H03 重名 409"
else
    bad "H03 重名：$code $(body)"
fi

# ---------- H04 错误密码 ----------
code=$(http POST /api/login '{"username":"alice","password":"wrong"}')
if [ "$code" = "401" ]; then ok "H04 错误密码 401"; else bad "H04 错误密码：$code"; fi

# ---------- H05 登录 ----------
code=$(http POST /api/login '{"username":"alice","password":"123456"}')
TA=$(json_token)
if [ "$code" = "200" ] && [ -n "$TA" ]; then
    ok "H05 登录拿到 token"
else
    bad "H05 登录：$code $(body)"
fi

# ---------- H06 未带 token ----------
code=$(http GET /api/me)
if [ "$code" = "401" ]; then ok "H06 未登录访问 /api/me 401"; else bad "H06 未登录：$code"; fi

# ---------- H07 带 token 查身份 ----------
code=$(http GET /api/me "" "$TA")
if [ "$code" = "200" ] && [ "$(json_field username)" = "alice" ]; then
    ok "H07 /api/me 返回 alice"
else
    bad "H07 /api/me：$code $(body)"
fi

# ---------- H08 在线列表 ----------
code=$(http GET /api/users "" "$TA")
if [ "$code" = "200" ] && grep -q '"alice"' "$TMP/body"; then
    ok "H08 在线列表包含 alice"
else
    bad "H08 在线列表：$code $(body)"
fi

# ---------- H09 第二个用户 ----------
http POST /api/register '{"username":"bob","password":"123456"}' >/dev/null
code=$(http POST /api/login '{"username":"bob","password":"123456"}')
TB=$(json_token)
if [ "$code" = "200" ] && [ -n "$TB" ]; then ok "H09 bob 登录"; else bad "H09 bob 登录：$code"; fi

# ---------- H10 群聊发送 ----------
code=$(http POST /api/messages '{"text":"hello"}' "$TA")
if [ "$code" = "200" ] && grep -q '"id"' "$TMP/body"; then
    ok "H10 群聊发送 200"
else
    bad "H10 群聊发送：$code $(body)"
fi

# ---------- H11 群聊可见（SSE） ----------
sse_dump "$TB" > "$TMP/sse_bob"
if grep -q '"hello"' "$TMP/sse_bob"; then
    ok "H11 bob 能通过 SSE 收到群聊消息"
else
    bad "H11 群聊可见：$(head -c 120 "$TMP/sse_bob")"
fi

# ---------- H12 私聊发送 ----------
code=$(http POST /api/messages '{"to":"bob","text":"pm-secret"}' "$TA")
if [ "$code" = "200" ]; then ok "H12 私聊发送 200"; else bad "H12 私聊发送：$code $(body)"; fi

# ---------- H13 私聊只有两端可见（SSE） ----------
sse_dump "$TB" > "$TMP/sse_bob"
if grep -q '"pm-secret"' "$TMP/sse_bob"; then
    ok "H13 收件人 bob 能通过 SSE 看到私聊"
else
    bad "H13 收件人看不到私聊：$(head -c 120 "$TMP/sse_bob")"
fi

http POST /api/register '{"username":"carol","password":"123456"}' >/dev/null
code=$(http POST /api/login '{"username":"carol","password":"123456"}')
TC=$(json_token)
sse_dump "$TC" > "$TMP/sse_carol"
if [ -z "$TC" ]; then
    bad "H14 carol 登录失败：$code $(body)"
elif grep -q '"pm-secret"' "$TMP/sse_carol"; then
    bad "H14 第三者能看到私聊：$(head -c 120 "$TMP/sse_carol")"
else
    ok "H14 第三者 carol 看不到私聊"
fi

# ---------- H15 SSE ----------
timeout 2 curl -sN "$BASE/api/events?after=0&token=$TA" > "$TMP/sse" 2>/dev/null || true
if grep -q 'data:' "$TMP/sse" && grep -q 'event: ready' "$TMP/sse"; then
    ok "H15 SSE 返回消息并带 ready 事件"
else
    bad "H15 SSE 输出异常：$(head -c 120 "$TMP/sse")"
fi

# ---------- H16 私聊不存在的人 ----------
code=$(http POST /api/messages '{"to":"nobody","text":"hi"}' "$TA")
if [ "$code" = "404" ]; then ok "H16 私聊不存在用户 404"; else bad "H16 私聊不存在：$code"; fi

# ---------- H17 登出后 token 失效 ----------
code=$(http POST /api/logout "" "$TA")
code2=$(http GET /api/me "" "$TA")
if [ "$code" = "200" ] && [ "$code2" = "401" ]; then
    ok "H17 登出后旧 token 401"
else
    bad "H17 登出：logout=$code me=$code2"
fi

stop_server

printf '\n通过 %d 项，失败 %d 项\n' "$PASS" "$FAIL"
[ "$FAIL" -eq 0 ]