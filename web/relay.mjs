// relay.mjs - Rover Core host relay. Zero dependencies (Node 18+).
//
//   QNX VM: rover_telemetry  --TCP 8080 (QEMU port forward)-->  this relay  --WebSocket-->  browser
//
// - Serves index.html at http://127.0.0.1:8090/
// - Keeps one TCP connection to the telemetry bridge (reconnects every second if it drops)
// - Each JSON line from the bridge goes to every browser as one WebSocket text message
// - Each WebSocket message from a browser (e.g. "drive 150 150 150 150") goes to the bridge as one line
//
// Usage: node relay.mjs [--tcp 127.0.0.1:8080] [--port 8090]
import http from "node:http";
import net from "node:net";
import crypto from "node:crypto";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const args = Object.fromEntries(process.argv.slice(2).reduce((a, v, i, all) => (v.startsWith("--") ? [...a, [v.slice(2), all[i + 1]]] : a), []));
const [TCP_HOST, TCP_PORT] = (args.tcp || "127.0.0.1:8080").split(":");
const HTTP_PORT = Number(args.port || 8090);
const DIR = path.dirname(fileURLToPath(import.meta.url));

// ---- WebSocket, the minimum we need (RFC 6455): handshake + text frames ----
const clients = new Set();

function wsSend(sock, text) {
  const data = Buffer.from(text);
  let head;
  if (data.length < 126) head = Buffer.from([0x81, data.length]);
  else if (data.length < 65536) { head = Buffer.alloc(4); head[0] = 0x81; head[1] = 126; head.writeUInt16BE(data.length, 2); }
  else { head = Buffer.alloc(10); head[0] = 0x81; head[1] = 127; head.writeBigUInt64BE(BigInt(data.length), 2); }
  sock.write(Buffer.concat([head, data]));
}

function wsFrames(sock, onText) {
  let buf = Buffer.alloc(0);
  sock.on("data", (chunk) => {
    buf = Buffer.concat([buf, chunk]);
    for (;;) {
      if (buf.length < 2) return;
      const op = buf[0] & 0x0f, masked = buf[1] & 0x80;
      let len = buf[1] & 0x7f, off = 2;
      if (len === 126) { if (buf.length < 4) return; len = buf.readUInt16BE(2); off = 4; }
      else if (len === 127) { if (buf.length < 10) return; len = Number(buf.readBigUInt64BE(2)); off = 10; }
      const need = off + (masked ? 4 : 0) + len;
      if (buf.length < need) return;
      let payload = buf.subarray(off + (masked ? 4 : 0), need);
      if (masked) { const mask = buf.subarray(off, off + 4); payload = Buffer.from(payload.map((b, i) => b ^ mask[i % 4])); }
      buf = buf.subarray(need);
      if (op === 0x1) onText(payload.toString());
      else if (op === 0x8) { sock.end(Buffer.from([0x88, 0])); return; }          // close
      else if (op === 0x9) sock.write(Buffer.concat([Buffer.from([0x8a, payload.length]), payload])); // ping -> pong
    }
  });
}

// ---- TCP link to the QNX telemetry bridge ----
let bridge = null, partial = "", linesIn = 0;
function connectBridge() {
  const s = net.connect(Number(TCP_PORT), TCP_HOST);
  s.setNoDelay(true);
  // Note: QEMU's port forward accepts the TCP connection on the host even when nothing listens
  // inside the VM (it then closes it). So the link only counts as "up" once real data arrives.
  s.on("connect", () => { bridge = s; });
  s.on("data", (d) => {
    partial += d.toString();
    let i;
    if (!s.live) { s.live = true; console.log(`relay: streaming from QNX bridge ${TCP_HOST}:${TCP_PORT}`); broadcast('{"relay":"up"}'); }
    while ((i = partial.indexOf("\n")) >= 0) { const line = partial.slice(0, i); partial = partial.slice(i + 1); if (line) { linesIn++; broadcast(line); } }
  });
  const retry = () => {
    if (bridge === s) bridge = null;
    if (s.live) { broadcast('{"relay":"down"}'); console.log("relay: bridge connection lost, retrying every 1 s"); }
    partial = ""; setTimeout(connectBridge, 1000);
  };
  s.on("error", () => {});
  s.on("close", retry);
}
function broadcast(line) { for (const c of clients) wsSend(c, line); }

// ---- HTTP: the page, plus the WebSocket upgrade on /ws ----
const server = http.createServer((req, res) => {
  const path_ = req.url.split("?")[0];                                   // ignore ?demo=1 etc.
  if (path_ === "/" || path_ === "/index.html") {
    res.writeHead(200, { "content-type": "text/html; charset=utf-8" });
    fs.createReadStream(path.join(DIR, "index.html")).pipe(res);
  } else if (req.url === "/favicon.ico") {
    res.writeHead(204); res.end();
  } else if (req.url === "/health") {
    res.writeHead(200, { "content-type": "application/json" });
    res.end(JSON.stringify({ bridge: !!(bridge && bridge.live), clients: clients.size, linesIn }));
  } else { res.writeHead(404); res.end(); }
});
server.on("upgrade", (req, sock) => {
  if (req.url !== "/ws") return sock.destroy();
  const accept = crypto.createHash("sha1").update(req.headers["sec-websocket-key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").digest("base64");
  sock.write(`HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ${accept}\r\n\r\n`);
  sock.setNoDelay(true);
  clients.add(sock);
  wsSend(sock, JSON.stringify({ relay: bridge && bridge.live ? "up" : "down" }));
  wsFrames(sock, (text) => {
    // Browser -> QNX. One command per line; strip newlines so a client can't inject extra commands.
    const cmd = text.replace(/[\r\n]/g, " ").trim().slice(0, 200);
    if (cmd && bridge) bridge.write(cmd + "\n");
  });
  sock.on("close", () => clients.delete(sock));
  sock.on("error", () => clients.delete(sock));
});
server.listen(HTTP_PORT, "127.0.0.1", () => console.log(`relay: open http://127.0.0.1:${HTTP_PORT}/`));
connectBridge();
