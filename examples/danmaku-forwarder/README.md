# danmaku-forwarder

把 DouyinSpy 的直播间广播转发给 pocket-tank 鱼缸，让直播间弹幕喂鱼/吓鱼。
只用 Python 标准库（`python3` 就能跑，不装 `websocket-client`）。

## 用法

```bash
# 鱼缸 IP 从串口 `danmaku status` 看（或路由器后台）
python3 forwarder.py --tank http://192.168.1.50

# 鱼缸设了 token（串口 `danmaku token <值>`）：
python3 forwarder.py --tank http://192.168.1.50 --token abc123
# 或环境变量：
DANMAKU_TOKEN=abc123 python3 forwarder.py --tank http://192.168.1.50

# DouyinSpy 不在默认 9999 端口时：
python3 forwarder.py --spy ws://127.0.0.1:10000 --tank http://192.168.1.50
```

断线 5 秒重连（无限重试，Ctrl-C 退出）。POST 失败（鱼缸 429/503/断网）
只记日志、不重发——弹幕丢了就丢了，不要补发造成“迟到的喂食”。

## 映射

| DouyinSpy `type` | → 鱼缸 | 说明 |
|---|---|---|
| `chat` | `chat` | 原样透传，鱼缸端判定“喂食/吓” |
| `gift` | `gift`，`count` 恒为 1 | **礼物数在 DouyinSpy 广播里已丢失**，不要从 content 猜数字 |
| `like` | `like`，`count` = 解析到的 N | 点赞数只在“点了N赞。”文本里，正则 `(\d+)` 解析，解析不到 → 1 |
| `member` | `follow` | 任务定的映射 |
| `follow` | `follow` | |
| `order` / `system` | 丢弃 | 下单/系统消息不进鱼缸 |

内容判定（“喂食/吃饭/饲料”→ 3 颗，“吓/跑/!!”→ 惊吓）由鱼缸端
`danmaku.c` 做，forwarder 不解析中文。

## 直接调鱼缸的示例（不用 forwarder 时）

```bash
# 喂食（HTTP，默认免鉴权时不用 -H）
curl -X POST http://192.168.1.50/api/danmaku \
  -H 'Content-Type: application/json' \
  -d '{"user":"阿强","content":"喂食","type":"chat"}'
# → {"ok":true,"queued":1}

# 有 token 时：
curl -X POST http://192.168.1.50/api/danmaku \
  -H 'Content-Type: application/json' \
  -H 'Authorization: Bearer abc123' \
  -d '{"user":"阿强","content":"吓！！","type":"chat"}'

# 礼物 30 个 / 点赞 120 次：
curl -X POST http://192.168.1.50/api/danmaku \
  -H 'Content-Type: application/json' \
  -d '{"user":"阿强","content":"送了礼物","type":"gift","count":30}'
curl -X POST http://192.168.1.50/api/danmaku \
  -H 'Content-Type: application/json' \
  -d '{"user":"阿强","content":"点了120赞","type":"like","count":120}'

# 返回码：200 入队成功；400 JSON 错；401 token 错；
#        429 限流（同用户 5 秒 1 条 / 全局 1 秒 5 条）；503 队列满（20 条）
```

WebSocket 调试（`/ws/danmaku`，握手用 `?token=` 鉴权）：

```bash
# 需 websocat（https://github.com/vi/websocat），或任何 WS 客户端：
websocat 'ws://192.168.1.50/ws/danmaku?token=abc123'
# 然后输入一行 JSON：{"user":"阿强","content":"喂食","type":"chat"}
# 无 token 时：websocat 'ws://192.168.1.50/ws/danmaku'
```

## 已知边界

- 本转发器的 WS 客户端是最小实现：**不支持分片帧**（continuation）和
  wss。DouyinSpy 的广播是单帧小文本，够用；如果以后 DouyinSpy 发大帧
  （content 超 64 KB）或分片，须换 `websocket-client`。
- `gift` 的 `count` 恒为 1 是 DouyinSpy 广播本身的限制，不是本程序的 bug。
  如果以后 DouyinSpy 广播补了礼物数字段，在 `map_message()` 里接上即可。
- forwarder 与鱼缸之间是明文 HTTP（局域网假设）。不要把鱼缸端口转发到公网；
  出门在外想用，先走 VPN 回家。
```

