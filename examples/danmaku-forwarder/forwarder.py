#!/usr/bin/env python3
"""danmaku-forwarder - DouyinSpy 广播 -> pocket-tank 鱼缸（草稿）

只用 Python 标准库，不依赖 websocket-client：
  - 最小 WS 客户端（socket + base64 + struct）：握手、单帧文本、ping->pong、
    126/127 长度。分片帧不支持——DouyinSpy 的广播是小文本帧，够用。
  - POST 用 urllib.request。

输入 : ws://127.0.0.1:9999（DouyinSpy 广播）
       消息 {"type","user","content","avatar"}，
       type ∈ chat/gift/member/like/follow/order/system
输出 : POST http://<鱼缸IP>/api/danmaku
       {"user","content","type","count?"}（见 DESIGN.md §3.1）

映射（只做透传 + 类型换算，不做内容判定——“喂食/吓”由鱼缸端判定）：
  chat   -> chat
  gift   -> gift，count 恒为 1（DouyinSpy 广播里礼物数已丢失，不要从 content 猜）
  like   -> like，count 从 content 的“点了N赞”里解析，解析不到 -> 1
  member -> follow
  follow -> follow
  order / system -> 丢弃

断线 5 秒重连；POST 失败（429/503/断网）只记日志、不重发。
token 从 --token 或环境变量 DANMAKU_TOKEN 取。

用法：
  python3 forwarder.py --tank http://192.168.1.50
  python3 forwarder.py --spy ws://127.0.0.1:9999 --tank http://192.168.1.50 --token abc123
"""
import argparse
import base64
import json
import os
import re
import socket
import struct
import sys
import time
import urllib.request
import urllib.error

LIKE_RE = re.compile(r"(\d+)")

# DouyinSpy -> 鱼缸 type 映射；不在表里的丢弃
TYPE_MAP = {
    "chat": "chat",
    "gift": "gift",
    "like": "like",
    "member": "follow",
    "follow": "follow",
}


def log(msg):
    print(f"[{time.strftime('%H:%M:%S')}] {msg}", flush=True)


class MinimalWSClient:
    """最小 WS 客户端：只够收 DouyinSpy 的小文本帧。"""

    def __init__(self, url):
        # 只支持 ws://host:port/path，不支持 wss://
        assert url.startswith("ws://"), "only ws:// is supported"
        rest = url[5:]
        hostport, _, path = rest.partition("/")
        host, _, port = hostport.partition(":")
        self.host = host
        self.port = int(port) if port else 80
        self.path = "/" + path if path else "/"
        self.sock = None

    def connect(self):
        key = base64.b64encode(os.urandom(16)).decode()
        self.sock = socket.create_connection((self.host, self.port), timeout=10)
        req = (
            f"GET {self.path} HTTP/1.1\r\n"
            f"Host: {self.host}:{self.port}\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n"
        )
        self.sock.sendall(req.encode())
        resp = b""
        while b"\r\n\r\n" not in resp:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError("handshake: connection closed")
            resp += chunk
        if b"101" not in resp.split(b"\r\n", 1)[0]:
            raise ConnectionError(f"handshake: not 101: {resp[:200]!r}")
        self._buf = b""

    def _read_exact(self, n):
        while len(self._buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("connection closed")
            self._buf += chunk
        out, self._buf = self._buf[:n], self._buf[n:]
        return out

    def _send_frame(self, opcode, payload):
        # 客户端帧必须 mask
        header = bytearray([0x80 | opcode])
        ln = len(payload)
        if ln < 126:
            header.append(0x80 | ln)
        elif ln < 65536:
            header.append(0x80 | 126)
            header += struct.pack(">H", ln)
        else:
            header.append(0x80 | 127)
            header += struct.pack(">Q", ln)
        mask = os.urandom(4)
        header += mask
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        self.sock.sendall(bytes(header) + masked)

    def recv_text(self):
        """收一帧文本；ping 回 pong；close 抛 ConnectionError。"""
        while True:
            b1, b2 = self._read_exact(2)
            opcode = b1 & 0x0F
            ln = b2 & 0x7F
            if ln == 126:
                ln = struct.unpack(">H", self._read_exact(2))[0]
            elif ln == 127:
                ln = struct.unpack(">Q", self._read_exact(8))[0]
            # 服务端发来的帧不 mask；若有 mask 位，读掉 4 字节再解
            mask = self._read_exact(4) if (b2 & 0x80) else None
            payload = self._read_exact(ln)
            if mask:
                payload = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
            if opcode == 0x1:  # text
                return payload.decode("utf-8", errors="replace")
            if opcode == 0x9:  # ping -> pong
                self._send_frame(0xA, payload)
                continue
            if opcode == 0x8:  # close
                raise ConnectionError("server closed")
            # 其它帧（continuation/binary）：丢弃。本客户端不支持分片帧，
            # DouyinSpy 的广播是单帧小文本，见 README 已知边界。
            continue

    def close(self):
        try:
            if self.sock:
                self._send_frame(0x8, b"")
                self.sock.close()
        except OSError:
            pass
        self.sock = None


def map_message(raw):
    """DouyinSpy 消息 -> 鱼缸 POST body；丢弃的返回 None。"""
    try:
        m = json.loads(raw)
    except json.JSONDecodeError:
        log(f"WARN: not json, dropped: {raw[:80]!r}")
        return None
    dtype = TYPE_MAP.get(m.get("type"))
    if dtype is None:
        return None  # order / system / 未知 type：丢弃
    user = m.get("user") or "匿名"
    content = m.get("content") or ""
    if not content:
        return None
    body = {"user": str(user)[:31], "content": str(content)[:127], "type": dtype}
    if dtype == "gift":
        # 礼物数在 DouyinSpy 广播里已丢失（见 README），恒为 1，不要猜。
        body["count"] = 1
    elif dtype == "like":
        # 点赞数只在“点了N赞。”文本里
        mm = LIKE_RE.search(str(content))
        body["count"] = int(mm.group(1)) if mm else 1
    return body


def post_to_tank(tank_url, token, body):
    data = json.dumps(body, ensure_ascii=False).encode("utf-8")
    req = urllib.request.Request(
        tank_url.rstrip("/") + "/api/danmaku",
        data=data,
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    if token:
        req.add_header("Authorization", f"Bearer {token}")
    try:
        with urllib.request.urlopen(req, timeout=5) as r:
            return r.status
    except urllib.error.HTTPError as e:
        return e.code
    except (urllib.error.URLError, TimeoutError, OSError) as e:
        log(f"WARN: POST failed: {e}")
        return 0


def main():
    ap = argparse.ArgumentParser(description="DouyinSpy -> pocket-tank danmaku forwarder")
    ap.add_argument("--spy", default="ws://127.0.0.1:9999",
                    help="DouyinSpy broadcast WS (default ws://127.0.0.1:9999)")
    ap.add_argument("--tank", required=True,
                    help="tank base URL, e.g. http://192.168.1.50")
    ap.add_argument("--token", default=os.environ.get("DANMAKU_TOKEN", ""),
                    help="danmaku token (or env DANMAKU_TOKEN)")
    args = ap.parse_args()

    log(f"forwarder: spy={args.spy} tank={args.tank} token={'set' if args.token else 'not set'}")
    while True:
        try:
            ws = MinimalWSClient(args.spy)
            ws.connect()
            log("connected to DouyinSpy")
            while True:
                body = map_message(ws.recv_text())
                if body is None:
                    continue
                st = post_to_tank(args.tank, args.token, body)
                if st == 200:
                    log(f"-> {body['type']} {body['user']}: {body['content'][:30]}")
                elif st in (429, 503):
                    log(f"WARN: tank {st}, dropped: {body['content'][:30]}")
                elif st == 401:
                    log("ERROR: tank 401 - token wrong, check --token / DANMAKU_TOKEN")
                elif st != 0:
                    log(f"WARN: tank HTTP {st}")
        except (ConnectionError, OSError, socket.timeout) as e:
            log(f"disconnected ({e}), reconnect in 5 s")
        except KeyboardInterrupt:
            log("stopped")
            return 0
        time.sleep(5)


if __name__ == "__main__":
    sys.exit(main())
