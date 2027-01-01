#!/usr/bin/env python3
"""
pad-cli.py — 手柄 UI,所有交互都走 swlink-cli 的常驻服务。

    swlink-cli --host 192.168.31.164 serve      # 先起常驻服务(没起也能用,自动回落直连)
    python3 scripts/pad-cli.py --host 192.168.31.164

它回答的问题是:把 CLI 变成「常驻 + 值合并」之后,手感能不能追上 App。

三点让手感追平 App:
  1. 本地立刻反馈 —— 按钮和摇杆帽不等设备回执就动。
  2. 后台串行 —— 交互扔进队列,UI 从不阻塞。
  3. 摇杆值合并 —— 队列里同一时刻只留最新一个摇杆值,旧的直接丢弃,
     所以积压不会越滚越大(这是 App 里拖不出粘滞感的原因)。

协议:经 swlink-cli serve 的 Unix socket,4 字节小端长度 + UTF-8 命令文本。
常驻服务不在时回落到「起一个 swlink-cli 进程」,功能不变,只是慢一些。

为什么界面用浏览器而不是 Tk:这台机器的 python3 自带 Tk 8.5.9,它的
Aqua 后端在现代 macOS 上画不出 Canvas(控件树里图元都在,屏幕一片白)。
"""

import argparse
import collections
import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time
import webbrowser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

CLI = "./mac/build/swlink-cli"

PAGE = r"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<title>SwLink 手柄 · 常驻服务</title>
<style>
:root { --bg:#14171d; --panel:#1a1e26; --key:#282d37; --keyhover:#3a414e;
        --accent:#528eff; --text:#e6eaf0; --dim:#969eac; --faint:#69707e; }
* { box-sizing:border-box; -webkit-tap-highlight-color:transparent; }
body { margin:0; background:#090a0d; color:var(--text);
       font:13px/1.5 -apple-system,"PingFang SC",system-ui,sans-serif;
       user-select:none; }
#top { padding:8px 14px; display:flex; gap:16px; align-items:center; }
#status { color:var(--dim); }
#stat { margin-left:auto; color:var(--faint); font-family:Menlo,monospace; }
#video { height:36vh; margin:0 12px; background:#090a0d; border-radius:10px;
         border:1px solid #1e232c; position:relative; cursor:crosshair; }
#video .hint { position:absolute; left:50%; top:50%; transform:translate(-50%,-50%);
               color:var(--faint); }
#pad { margin:10px 12px; background:var(--bg); border-radius:14px; padding:14px 26px; }
.row { display:flex; align-items:center; }
.row.shoulders { justify-content:space-between; margin-bottom:10px; }
.row.mid { gap:26px; justify-content:space-between; margin-bottom:10px; }
.row.sys { justify-content:center; gap:14px; }
.bar, .round, .sys {
  background:var(--key); color:var(--text); border:1px solid rgba(255,255,255,.10);
  border-radius:999px; height:32px; padding:0 22px; font-weight:600;
  font-size:12px; cursor:pointer; }
.round { width:42px; height:42px; padding:0; }
.bar.on, .round.on, .sys.on { background:var(--accent); color:#fff; }
.sys  { width:32px; height:32px; padding:0; display:flex; align-items:center;
        justify-content:center; }
.sys .ic { width:12px; height:12px; position:relative; }
.sys .ic.minus::before { content:''; position:absolute; left:0; top:5px;
  width:12px; height:2px; background:currentColor; }
.sys .ic.plus::before { content:''; position:absolute; left:0; top:5px;
  width:12px; height:2px; background:currentColor; }
.sys .ic.plus::after { content:''; position:absolute; left:5px; top:0;
  width:2px; height:12px; background:currentColor; }
.sys .ic.home::before { content:''; position:absolute; left:1px; top:1px;
  width:10px; height:10px; border:2px solid currentColor; border-radius:2px; }
.sys .ic.shot::before { content:''; position:absolute; left:0; top:0;
  width:12px; height:12px; border:2px solid currentColor; border-radius:2px; }
.dpad { position:relative; width:120px; height:96px; }
.dpad .round, .faces .round { position:absolute; }
.dpad .up    { left:39px; top:0; }
.dpad .down  { left:39px; top:54px; }
.dpad .left  { left:6px;  top:27px; }
.dpad .right { left:72px; top:27px; }
.faces { position:relative; width:120px; height:96px; }
.faces .y { left:39px; top:0;   background:#f5c542; color:#14171d; }
.faces .x { left:6px;  top:27px; background:#4a90e2; color:#14171d; }
.faces .b { left:39px; top:54px; background:#eb5757; color:#14171d; }
.faces .a { left:72px; top:27px; background:#50c878; color:#14171d; }
.stick { position:relative; width:132px; height:132px; border-radius:50%;
  background:#0f1116; border:1px solid rgba(255,255,255,.12);
  display:flex; align-items:center; justify-content:center;
  touch-action:none; cursor:grab; flex:none; }
.stick .knob { width:48px; height:48px; border-radius:50%; background:#2a3140;
  border:1px solid rgba(255,255,255,.18); box-shadow:0 2px 6px #000a;
  pointer-events:none; }
.stick .cap { position:absolute; top:-18px; left:0; right:0; text-align:center;
  color:var(--faint); font-size:11px; }
.stick .cross { position:absolute; background:rgba(255,255,255,.08); }
#row-script { display:flex; gap:8px; align-items:center; margin:8px 12px 14px; }
#script { flex:1; background:var(--panel); color:var(--text); border:none;
  border-radius:8px; padding:8px 10px; font-family:Menlo,monospace; font-size:12px; }
.btn { background:var(--panel); color:var(--text); border:none; border-radius:8px;
  padding:8px 18px; cursor:pointer; }
.btn:hover { background:var(--keyhover); }
</style>
</head>
<body>
<div id="top">
  <span id="status">就绪 · 本地立刻反馈,命令后台串行</span>
  <span id="stat"></span>
</div>

<div id="video"><span class="hint">点这里 = touch(按 1280×720 反算坐标)</span></div>

<div id="pad">
  <div class="row shoulders">
    <div style="display:flex;gap:14px">
      <button class="bar" data-id="zl">ZL</button>
      <button class="bar" data-id="l">L</button>
    </div>
    <div style="display:flex;gap:14px">
      <button class="bar" data-id="r">R</button>
      <button class="bar" data-id="zr">ZR</button>
    </div>
  </div>

  <div class="row mid">
    <div class="stick" data-axis="l">
      <span class="cap">左摇杆</span>
      <div class="cross" style="left:50%;top:10%;width:1px;height:80%"></div>
      <div class="cross" style="top:50%;left:10%;height:1px;width:80%"></div>
      <div class="knob"></div>
    </div>
    <div class="dpad">
      <button class="round up"    data-id="up">↑</button>
      <button class="round left"  data-id="left">←</button>
      <button class="round right" data-id="right">→</button>
      <button class="round down"  data-id="down">↓</button>
    </div>
    <div class="faces">
      <button class="round y" data-id="y">Y</button>
      <button class="round x" data-id="x">X</button>
      <button class="round b" data-id="b">B</button>
      <button class="round a" data-id="a">A</button>
    </div>
    <div class="stick" data-axis="r">
      <span class="cap">右摇杆</span>
      <div class="cross" style="left:50%;top:10%;width:1px;height:80%"></div>
      <div class="cross" style="top:50%;left:10%;height:1px;width:80%"></div>
      <div class="knob"></div>
    </div>
  </div>

  <div class="row sys">
    <button class="sys" data-id="minus"><span class="ic minus"></span></button>
    <button class="sys" data-id="home"><span class="ic home"></span></button>
    <button class="sys" data-id="capture"><span class="ic shot"></span></button>
    <button class="sys" data-id="plus"><span class="ic plus"></span></button>
  </div>
</div>

<div id="row-script">
  <span style="color:var(--faint)">脚本</span>
  <input id="script" value="hold:stick:16000x0, a, wait:400">
  <button class="btn" id="btn-act">执行</button>
  <button class="btn" id="btn-auto">循环</button>
</div>

<script>
const STICK_FULL = 32767, Travel = 0.62;
/* 发出去就返回 —— UI 永远不等设备。等回执的是服务端 worker */
function fire(argv) {
  fetch('/run', { method:'POST', body: JSON.stringify({ argv }) }).catch(()=>{});
}

/* 按键:按下立刻高亮,90ms 后复位(脉冲手感),同时把命令扔出去 */
document.querySelectorAll('[data-id]').forEach(el => {
  const id = el.dataset.id;
  el.addEventListener('pointerdown', e => {
    e.preventDefault();
    if (e.shiftKey) {
      const on = el.classList.toggle('on');
      fire([on ? 'keydown' : 'keyup', id]);
      return;
    }
    el.classList.add('on');
    setTimeout(() => el.classList.remove('on'), 90);
    fire(['key', id]);
  });
});

/* 摇杆:摇杆帽立刻跟手,值经节流后发给服务端;服务端只保留最新值 */
document.querySelectorAll('.stick').forEach(el => {
  const knob = el.querySelector('.knob');
  const axis = el.dataset.axis;
  let active = null, sent = [0, 0], pend = null;

  function flush() {
    pend = null;
    const v = sent[0], u = sent[1];
    if (axis === 'r') fire(['stick', '0', '0', String(v), String(u)]);
    else             fire(['stick', String(v), String(u), '0', '0']);
  }

  function apply(e) {
    const r = el.getBoundingClientRect();
    const rad = r.width / 2 * Travel;
    let nx = (e.clientX - (r.left + r.width / 2)) / rad;
    let ny = (e.clientY - (r.top + r.height / 2)) / rad;
    const m = Math.hypot(nx, ny);
    if (m > 1) { nx /= m; ny /= m; }
    /* 本地立刻动 —— 不等任何网络 */
    knob.style.transform = 'translate(' + (nx * rad) + 'px,' + (ny * rad) + 'px)';
    const v = Math.round(nx * STICK_FULL);
    const u = Math.round(-ny * STICK_FULL);
    if (v === sent[0] && u === sent[1]) return;
    sent = [v, u];
    if (!pend) pend = setTimeout(flush, 16);   /* 每帧最多发一次 */
  }
  el.addEventListener('pointerdown', e => {
    active = e.pointerId; el.setPointerCapture(e.pointerId);
    el.style.cursor = 'grabbing'; apply(e); e.preventDefault();
  });
  el.addEventListener('pointermove', e => { if (e.pointerId === active) apply(e); });
  function up(e) {
    if (e.pointerId !== active) return;
    active = null; sent = [0, 0]; el.style.cursor = 'grab';
    knob.style.transform = 'translate(0,0)';
    fire(['stick', '0', '0', '0', '0']);
  }
  el.addEventListener('pointerup', up);
  el.addEventListener('pointercancel', up);
});

$('#video').addEventListener('click', e => {
  const r = e.currentTarget.getBoundingClientRect();
  const x = Math.round((e.clientX - r.left) / r.width * 1280);
  const y = Math.round((e.clientY - r.top) / r.height * 720);
  fire(['touch', String(x), String(y)]);
});
$('#btn-act').onclick = () => fire(['act', $('#script').value]);
$('#btn-auto').onclick = () => fire(['auto', $('#script').value, '--for', '3']);

/* 状态轮询:只显示服务端最近执行了什么、耗时多少 */
const statEl = $('#stat'), statusEl = $('#status');
setInterval(async () => {
  try {
    const j = await (await fetch('/status')).json();
    statEl.textContent = (j.daemon ? 'serve' : '直连') +
      ' · 队列 ' + j.pending + ' · 上次 ' + j.lastMs.toFixed(0) + 'ms';
    if (j.lastErr) statusEl.textContent = '✗ ' + j.lastErr;
    else if (j.last) statusEl.textContent = j.last + '  →  ' + j.lastMs.toFixed(0) + 'ms';
  } catch (e) {}
}, 400);
</script>
</body>
</html>
"""


class Bridge:
    """队列 + 摇杆值合并。worker 串行执行,key 按顺序、stick 只留最新"""

    def __init__(self, cli, host, file_port):
        self.cli = cli
        self.host = host or ""
        self.file_port = file_port
        uid = os.getuid()
        target = "usb" if not self.host else self.host + (
            ":%d" % file_port if file_port else "")
        self.sock_path = "/tmp/swlink-%d-%s.sock" % (uid, target)

        self.cv = threading.Condition()
        self.key_q = collections.deque()      # 有序事件(key/keydown/keyup/touch/act/auto)
        self.stick_dirty = False
        self.stick_val = (0, 0, 0, 0)
        self.last = ""
        self.last_ms = 0.0
        self.last_err = ""
        self.daemon = False
        threading.Thread(target=self._worker, daemon=True).start()

    # ---- 与 swlink-cli serve 的帧协议 ----
    def _recvn(self, s, n):
        buf = b""
        while len(buf) < n:
            k = s.recv(n - len(buf))
            if not k:
                return None
            buf += k
        return buf

    def _daemon_call(self, line):
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.settimeout(30)
            s.connect(self.sock_path)
            data = line.encode("utf-8")
            s.sendall(struct.pack("<I", len(data)) + data)
            hdr = self._recvn(s, 4)
            if not hdr:
                s.close()
                return None
            n = struct.unpack("<I", hdr)[0]
            body = self._recvn(s, n)
            s.close()
            if body is None:
                return None
            return (body[:1] == b"0", body[1:].decode("utf-8", "replace"))
        except Exception:
            return None

    def _run(self, argv):
        t0 = time.monotonic()
        res = None
        if os.path.exists(self.sock_path):
            res = self._daemon_call(" ".join(argv))
        self.daemon = res is not None
        if res is None:                       # 回落到起进程,功能不变
            base = [self.cli]
            if self.host:
                base += ["--host", self.host]
            if self.file_port:
                base += ["--port", str(self.file_port)]
            try:
                p = subprocess.run(base + argv, capture_output=True, text=True, timeout=30)
                ok = p.returncode == 0
                text = ((p.stdout or "") + (p.stderr or "")).strip()
            except Exception as e:
                ok, text = False, str(e)
        else:
            ok, text = res
        ms = (time.monotonic() - t0) * 1000.0
        with self.cv:
            self.last = " ".join(argv[:2])
            self.last_ms = ms
            self.last_err = "" if ok else text.splitlines()[-1][:120] if text else "失败"
        return ok, text

    def submit(self, argv):
        """入队,立即返回。粘性值(摇杆)只保留最新一份"""
        if not argv:
            return
        if argv[0] == "stick":
            v = [int(x) for x in argv[1:5]] if len(argv) >= 5 else [0, 0, 0, 0]
            with self.cv:
                self.stick_val = tuple(v)
                self.stick_dirty = True
                self.cv.notify()
            return
        with self.cv:
            self.key_q.append(argv)
            self.cv.notify()

    def _worker(self):
        while True:
            with self.cv:
                while not self.key_q and not self.stick_dirty:
                    self.cv.wait()
                if self.key_q:
                    argv = self.key_q.popleft()
                else:
                    argv = ["stick"] + [str(x) for x in self.stick_val]
                    self.stick_dirty = False
            self._run(argv)

    def pending(self):
        with self.cv:
            return len(self.key_q) + (1 if self.stick_dirty else 0)


class Handler(BaseHTTPRequestHandler):
    bridge = None

    def log_message(self, fmt, *args):
        pass                                   # 别刷屏

    def do_GET(self):
        if self.path.split("?")[0] != "/":
            self._send_json({"ok": True})
            return
        body = PAGE.encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        if self.path != "/run":
            self.send_error(404)
            return
        try:
            n = int(self.headers.get("Content-Length", "0"))
            req = json.loads(self.rfile.read(n).decode("utf-8"))
            argv = [str(x) for x in req.get("argv", [])]
        except Exception as e:
            self._send_json({"ok": False, "err": str(e)})
            return
        self.bridge.submit(argv)
        self._send_json({"ok": True, "queued": True})

    def _send_json(self, obj):
        body = json.dumps(obj).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def main():
    ap = argparse.ArgumentParser(description="手柄 UI(交互都走 swlink-cli 常驻服务)")
    ap.add_argument("--host", help="局域网 IP;不填则走 USB")
    ap.add_argument("--port", type=int, help="文件通道端口,默认 12347")
    ap.add_argument("--http-port", type=int, default=8765)
    ap.add_argument("--cli", default=CLI)
    ap.add_argument("--no-open", action="store_true")
    a = ap.parse_args()

    cli = os.path.expanduser(a.cli)
    if not os.access(cli, os.X_OK):
        print("找不到可执行的 swlink-cli: %s" % cli)
        print("先构建: cd mac && cmake -S . -B build && cmake --build build --target swlink-cli")
        return 1

    Handler.bridge = Bridge(cli, a.host, a.port)
    Handler.do_GET_status = None
    srv = ThreadingHTTPServer(("127.0.0.1", a.http_port), Handler)

    # /status:直接在 do_GET 里加一条
    orig_get = Handler.do_GET
    def do_get(self):
        if self.path == "/status":
            b = Handler.bridge
            self._send_json({"ok": True, "daemon": b.daemon, "pending": b.pending(),
                             "last": b.last, "lastMs": b.last_ms, "lastErr": b.last_err})
            return
        orig_get(self)
    Handler.do_GET = do_get

    url = "http://127.0.0.1:%d/" % a.http_port
    print("桥已起:%s" % url)
    print("  CLI: %s %s" % (cli, ("--host " + a.host) if a.host else "(USB)"))
    if os.path.exists(Handler.bridge.sock_path):
        print("  找到常驻服务: %s" % Handler.bridge.sock_path)
    else:
        print("  没找到常驻服务(会用回落直连,每条起一个进程)")
        print("  想更快: %s %s serve" % (cli, ("--host " + a.host) if a.host else ""))
    print("  Ctrl-C 停止")
    if not a.no_open:
        threading.Timer(0.4, lambda: webbrowser.open(url)).start()
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        print("\n停止")
    return 0


if __name__ == "__main__":
    sys.exit(main())
