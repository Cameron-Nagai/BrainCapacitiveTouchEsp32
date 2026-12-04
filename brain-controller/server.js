// Brain controller — standalone replacement for the Node-RED "Brain" flow.
// Boards send /crt/<id>/touch ,i to UDP <listenPort>; this app debounces the
// per-node state, then fires user-defined OSC rules based on which nodes are
// on and how many (N) are on. Everything is editable from the web UI.
//
// Zero dependencies: node server.js  ->  http://localhost:<uiPort>
"use strict";

const dgram = require("dgram");
const http = require("http");
const fs = require("fs");
const path = require("path");
const osc = require("./osc");

const DIR = __dirname;
const CONFIG_PATH = path.join(DIR, "config.json");

// ------------------------------------------------------------------ config
function defaultConfig() {
  return {
    listenPort: 9000,
    uiPort: 8088,
    nodeCount: 6,
    releaseGraceMs: 500,
    offlineMs: 5000,
    resendIntervalS: 10,
    // incoming OSC: {i} marks the node id in the address; argIndex picks
    // which argument carries the on/off value (nonzero/true = on).
    inputs: [{ pattern: "/crt/{i}/touch", argIndex: 0 }],
    targets: {
      state:    { ip: "127.0.0.1", port: 8000 },
      brain:    { ip: "127.0.0.1", port: 8001 },
      eyes:     { ip: "127.0.0.1", port: 8002 },
      crt:      { ip: "127.0.0.1", port: 8003 },
      podiums:  { ip: "127.0.0.1", port: 8004 },
      pulse:    { ip: "127.0.0.1", port: 8005 },
      resolume: { ip: "127.0.0.1", port: 7000 },
    },
    // node rule: {enabled, node:1..N|"any", event:on|off|change|state,
    //             edge:bool, target, address, args:[{type,value}]}
    nodeRules: [
      { enabled: true, node: "any", event: "state", edge: false,
        target: "podiums", address: "/podium/{i}/screen",
        args: [{ type: "int", value: "{state?0:1}" }] },
      { enabled: true, node: "any", event: "state", edge: false,
        target: "pulse", address: "/pulse/{i}/mode",
        args: [{ type: "string", value: "{state?heartbeat:white}" }] },
      { enabled: true, node: "any", event: "change", edge: true,
        target: "resolume",
        address: "/composition/layers/{i}/clips/{state?2:1}/connect",
        args: [{ type: "int", value: "1" }] },
    ],
    // count rule: {enabled, when:"*"|"3"|"1,3"|"1-3"|">=4"|"<2",
    //              target, address, args:[...]}
    countRules: [
      { enabled: true, when: "*", target: "state",
        address: "/brain/n", args: [{ type: "int", value: "{ncap}" }] },
      { enabled: true, when: "*", target: "state",
        address: "/finale", args: [{ type: "int", value: "{finale}" }] },
      { enabled: true, when: "*", target: "brain",
        address: "/brain/level", args: [{ type: "int", value: "{ncap}" }] },
      { enabled: true, when: "0", target: "brain",
        address: "/brain/scene", args: [{ type: "string", value: "idle" }] },
      { enabled: true, when: "1", target: "brain",
        address: "/brain/scene", args: [{ type: "string", value: "stress3" }] },
      { enabled: true, when: "2", target: "brain",
        address: "/brain/scene", args: [{ type: "string", value: "stress2" }] },
      { enabled: true, when: "3", target: "brain",
        address: "/brain/scene", args: [{ type: "string", value: "stress1" }] },
      { enabled: true, when: ">=4", target: "brain",
        address: "/brain/scene", args: [{ type: "string", value: "finale" }] },
      { enabled: true, when: "*", target: "eyes",
        address: "/eyes/stress", args: [{ type: "int", value: "{4-n}" }] },
    ],
  };
}

let config;
try {
  config = JSON.parse(fs.readFileSync(CONFIG_PATH, "utf8"));
} catch {
  config = defaultConfig();
  fs.writeFileSync(CONFIG_PATH, JSON.stringify(config, null, 2));
}
const NCAP = 4; // scenes defined for 0..4 (matches the node-red flow)
// migrate single-pattern configs to the list form
if (!config.inputs) {
  config.inputs = [config.input || { pattern: "/crt/{i}/touch", argIndex: 0 }];
}

// Build a regex per input pattern: literal text with {i} -> node id.
let inputRes = [];
function compileInput() {
  const esc = s => s.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
  inputRes = config.inputs.map(inp => ({
    re: new RegExp("^" + String(inp.pattern || "")
         .split("{i}").map(esc).join("(\\d+)") + "$"),
    argIndex: inp.argIndex || 0,
  }));
}
compileInput();

function parseInput(buf) {
  const m = osc.decode(buf);
  if (!m) return null;
  for (const inp of inputRes) {
    const mm = inp.re.exec(m.address);
    if (!mm) continue;
    const v = m.args[inp.argIndex];
    const touched = typeof v === "number" ? v !== 0
                  : typeof v === "boolean" ? v
                  : v != null && v !== "0" && v !== "false";
    return { id: +mm[1], touched };
  }
  return null;
}

// ------------------------------------------------------------------ state
const nodes = {}; // id -> {raw, effective, lastSeen, timer, sim}
function resetNodes() {
  for (const k of Object.keys(nodes)) {
    if (nodes[k].timer) clearTimeout(nodes[k].timer);
    delete nodes[k];
  }
  for (let i = 1; i <= config.nodeCount; i++) {
    nodes[i] = { raw: 0, effective: 0, lastSeen: 0, timer: null, sim: false };
  }
}
resetNodes();

function podiumState() {
  const pods = [];
  let n = 0;
  for (let i = 1; i <= config.nodeCount; i++) {
    pods.push(nodes[i].effective);
    n += nodes[i].effective;
  }
  return { n, podiums: pods };
}

// ------------------------------------------------------------------ log/SSE
const logBuf = [];
const sseClients = new Set();
function log(msg, extra) {
  const entry = { t: Date.now(), msg, ...extra };
  logBuf.push(entry);
  if (logBuf.length > 300) logBuf.shift();
  sseSend({ type: "log", entry });
  console.log(msg);
}
function sseSend(obj) {
  const data = `data: ${JSON.stringify(obj)}\n\n`;
  for (const res of sseClients) {
    try { res.write(data); } catch { sseClients.delete(res); }
  }
}

// ------------------------------------------------------------------ rules
// Template vars: {i} node id, {state} 0/1, {n} count, {ncap} min(n,4),
// {finale} all-on 0/1, {a-b} arithmetic on n, {var?yes:no} ternary.
function fill(tpl, ctx) {
  return String(tpl).replace(/\{([^{}?]+)(?:\?([^{}:]*):([^{}]*))?\}/g,
    (m, expr, yes, no) => {
      let v;
      const arith = /^n\s*([-+*\/])\s*(\d+)$/.exec(expr.trim()) ||
                    /^(\d+)\s*([-+*\/])\s*n$/.exec(expr.trim());
      if (expr === "i") v = ctx.i;
      else if (expr === "n") v = ctx.n;
      else if (expr === "ncap") v = Math.min(ctx.n, NCAP);
      else if (expr === "state") v = ctx.state;
      else if (expr === "finale") v = ctx.n >= config.nodeCount ? 1 : 0;
      else if (arith) {
        const a = arith[1].match(/\d/) ? Number(arith[1]) : ctx.n;
        const b = arith[1].match(/\d/) ? ctx.n : Number(arith[2]);
        const op = arith[1].match(/\d/) ? arith[2] : arith[1];
        v = op === "-" ? a - b : op === "+" ? a + b : op === "*" ? a * b : a / b;
      } else return m;
      if (yes !== undefined) return v ? yes : no;
      return String(v);
    });
}

function buildArgs(args, ctx) {
  return (args || []).map(a => {
    const v = fill(a.value, ctx);
    if (a.type === "int") { const n = parseInt(v, 10); return Number.isNaN(n) ? 0 : n; }
    if (a.type === "float") { const f = parseFloat(v); return Number.isNaN(f) ? 0 : f; }
    if (a.type === "bool") return v === "1" || v === "true" || v === "yes";
    return v;
  });
}

// when: "*" | "3" | "1,3" | "1-3" | ">=4" | "<=2" | ">1" | "<5"
function whenMatches(when, n) {
  const w = String(when == null ? "*" : when).trim();
  if (w === "*" || w === "" || w === "any") return true;
  const cmp = /^(>=|<=|>|<)\s*(\d+)$/.exec(w);
  if (cmp) {
    const k = +cmp[2];
    return cmp[1] === ">=" ? n >= k : cmp[1] === "<=" ? n <= k
         : cmp[1] === ">" ? n > k : n < k;
  }
  const range = /^(\d+)\s*-\s*(\d+)$/.exec(w);
  if (range) return n >= +range[1] && n <= +range[2];
  return w.split(",").map(s => +s.trim()).includes(n);
}

const udpOut = dgram.createSocket("udp4");
function sendOsc(targetName, address, args, ruleLabel) {
  const t = config.targets[targetName];
  if (!t) { log(`rule "${ruleLabel}": unknown target "${targetName}"`); return; }
  let payload;
  try { payload = osc.encode(address, args); }
  catch (e) { log(`rule "${ruleLabel}": encode failed: ${e.message}`); return; }
  udpOut.send(payload, t.port, t.ip, err => {
    if (err) log(`send ${address} -> ${targetName} failed: ${err.message}`);
  });
  const argStr = args.map(a => JSON.stringify(a)).join(" ");
  sseSend({ type: "sent", entry: { t: Date.now(),
    msg: `${targetName} ${t.ip}:${t.port} ${address} ${argStr}` } });
  log(`-> ${targetName} ${address} ${argStr}`, { quiet: true });
}

// Fire all rules for one emit. changedId=0 means a resend (no node changed).
function emitScene(changedId) {
  const { n, podiums } = podiumState();
  for (let i = 1; i <= config.nodeCount; i++) {
    const st = podiums[i - 1];
    const ctx = { i, state: st, n };
    for (const r of config.nodeRules) {
      if (!r.enabled) continue;
      const rn = String(r.node).trim().toLowerCase();
      if (rn !== "any" && rn !== "all" && rn !== "*" && +rn !== i) continue;
      const isChanged = i === changedId;
      const ev = r.event || "state";
      const fire =
        ev === "state" ? true :
        ev === "change" ? isChanged :
        ev === "on" ? (st === 1 && (!r.edge || isChanged)) :
        ev === "off" ? (st === 0 && (!r.edge || isChanged)) : false;
      if (!fire) continue;
      const args = buildArgs(r.args, ctx);
      sendOsc(r.target, fill(r.address, ctx), args,
        `${ev} node${i}`);
    }
  }
  const ctx = { i: 0, state: 0, n };
  for (const r of config.countRules) {
    if (!r.enabled || !whenMatches(r.when, n)) continue;
    sendOsc(r.target, fill(r.address, ctx), buildArgs(r.args, ctx),
      `n=${n} (${r.when})`);
  }
  sseSend({ type: "state", state: statePayload() });
}

function statePayload() {
  const { n, podiums } = podiumState();
  return {
    n, podiums,
    nodes: Object.keys(nodes).map(k => ({
      id: +k, raw: nodes[k].raw, effective: nodes[k].effective,
      lastSeen: nodes[k].lastSeen, sim: nodes[k].sim,
    })),
  };
}

// ------------------------------------------------------------ touch input
function applyTouch(id, touched, opts = {}) {
  const q = nodes[id];
  if (!q) return;
  if (opts.sim) q.sim = true; else q.sim = false;
  q.lastSeen = Date.now();
  q.raw = touched ? 1 : 0;

  if (q.raw === 1) {
    if (q.timer) { clearTimeout(q.timer); q.timer = null; }
    if (q.effective !== 1) {
      q.effective = 1;
      emitScene(id);
    }
  } else {
    if (q.effective === 1 && !q.timer) {
      q.timer = setTimeout(() => {
        q.timer = null;
        if (q.raw === 0 && q.effective === 1) {
          q.effective = 0;
          emitScene(id);
        }
      }, config.releaseGraceMs);
    }
  }
  sseSend({ type: "state", state: statePayload() });
}

let udpInSock = null;
function bindUdp() {
  if (udpInSock) { try { udpInSock.close(); } catch { /* not bound */ } }
  const sock = dgram.createSocket("udp4");
  sock.on("message", buf => {
    const t = parseInput(buf);
    if (t) applyTouch(t.id, t.touched);
  });
  sock.on("error", e => log(`udp in error: ${e.message}`));
  sock.bind(config.listenPort, () =>
    log(`listening for ${config.inputs.map(i => i.pattern).join(", ")} on UDP ${config.listenPort}`));
  udpInSock = sock;
}
bindUdp();

setInterval(() => {
  const now = Date.now();
  for (let i = 1; i <= config.nodeCount; i++) {
    const q = nodes[i];
    if (q.effective === 1 && !q.sim && now - q.lastSeen > config.offlineMs) {
      q.effective = 0;
      if (q.timer) { clearTimeout(q.timer); q.timer = null; }
      log(`node ${i} offline (silent > ${config.offlineMs} ms) — forced off`);
      emitScene(i);
    }
  }
}, 1000);

setInterval(() => emitScene(0), Math.max(2, config.resendIntervalS) * 1000);

// ------------------------------------------------------------------ HTTP
const server = http.createServer((req, res) => {
  const url = new URL(req.url, "http://x");
  const send = (code, body, type = "application/json") => {
    res.writeHead(code, { "Content-Type": type });
    res.end(typeof body === "string" || Buffer.isBuffer(body)
      ? body : JSON.stringify(body));
  };
  const readBody = cb => {
    let d = "";
    req.on("data", c => (d += c));
    req.on("end", () => { try { cb(JSON.parse(d || "{}")); } catch { send(400, { error: "bad json" }); } });
  };

  if (url.pathname === "/") {
    return send(200, fs.readFileSync(path.join(DIR, "public", "index.html")),
      "text/html");
  }
  if (url.pathname === "/api/events") {
    res.writeHead(200, { "Content-Type": "text/event-stream",
      "Cache-Control": "no-cache", Connection: "keep-alive" });
    res.write("\n");
    sseClients.add(res);
    req.on("close", () => sseClients.delete(res));
    return;
  }
  if (url.pathname === "/api/state") return send(200, statePayload());
  if (url.pathname === "/api/log") return send(200, logBuf.slice(-100));
  if (url.pathname === "/api/config" && req.method === "GET") {
    return send(200, config);
  }
  if (url.pathname === "/api/config" && req.method === "POST") {
    return readBody(body => {
      const old = { listenPort: config.listenPort, nodeCount: config.nodeCount };
      config = body;
      if (!config.inputs) {
        config.inputs = [config.input || { pattern: "/crt/{i}/touch", argIndex: 0 }];
      }
      compileInput();
      fs.writeFileSync(CONFIG_PATH, JSON.stringify(config, null, 2));
      if (config.nodeCount !== old.nodeCount) resetNodes();
      if (config.listenPort !== old.listenPort) bindUdp();
      log("config saved");
      send(200, { ok: true });
      emitScene(0);
    });
  }
  if (url.pathname === "/api/sim" && req.method === "POST") {
    return readBody(b => {
      applyTouch(+b.node, !!b.touched, { sim: true });
      send(200, { ok: true });
    });
  }
  if (url.pathname === "/api/send" && req.method === "POST") {
    return readBody(b => {
      sendOsc(b.target, b.address, b.args || [], "manual");
      send(200, { ok: true });
    });
  }
  if (url.pathname === "/api/resend" && req.method === "POST") {
    emitScene(0);
    return send(200, { ok: true });
  }
  send(404, { error: "not found" });
});

server.listen(config.uiPort, () =>
  log(`web UI: http://localhost:${config.uiPort}`));
