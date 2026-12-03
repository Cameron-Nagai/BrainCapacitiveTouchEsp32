// Minimal OSC 1.0 codec — single messages only, no bundles.
"use strict";

function pad4(n) { return (n + 3) & ~3; }

function encStr(s) {
  const b = Buffer.from(String(s), "utf8");
  const out = Buffer.alloc(pad4(b.length + 1));
  b.copy(out);
  return out;
}

// encode(address, args) -> Buffer
// arg types: number (int->i, float->f), string -> s, boolean -> T/F (no bytes)
function encode(address, args) {
  args = Array.isArray(args) ? args : [];
  let tag = ",";
  const parts = [];
  for (const a of args) {
    if (typeof a === "boolean") {
      tag += a ? "T" : "F";
    } else if (typeof a === "number" && Number.isInteger(a)) {
      tag += "i";
      const b = Buffer.alloc(4);
      b.writeInt32BE(a);
      parts.push(b);
    } else if (typeof a === "number") {
      tag += "f";
      const b = Buffer.alloc(4);
      b.writeFloatBE(a);
      parts.push(b);
    } else {
      tag += "s";
      parts.push(encStr(a));
    }
  }
  return Buffer.concat([encStr(address), encStr(tag), ...parts]);
}

// decode(buf) -> { address, args } | null
function decode(buf) {
  if (!Buffer.isBuffer(buf) || buf.length < 8) return null;

  function readStr(start) {
    let end = start;
    while (end < buf.length && buf[end] !== 0) end++;
    if (end >= buf.length) return null;
    return { s: buf.toString("utf8", start, end), next: pad4(end + 1) };
  }

  const addr = readStr(0);
  if (!addr) return null;
  const tags = readStr(addr.next);
  if (!tags || tags.s.charAt(0) !== ",") return null;

  let off = tags.next;
  const args = [];
  for (const t of tags.s.slice(1)) {
    if (t === "i") {
      if (off + 4 > buf.length) return null;
      args.push(buf.readInt32BE(off)); off += 4;
    } else if (t === "f") {
      if (off + 4 > buf.length) return null;
      args.push(buf.readFloatBE(off)); off += 4;
    } else if (t === "s" || t === "S") {
      const r = readStr(off);
      if (!r) return null;
      args.push(r.s); off = r.next;
    } else if (t === "b") {
      if (off + 4 > buf.length) return null;
      off += 4 + pad4(buf.readInt32BE(off));
    } else if (t === "T") args.push(true);
    else if (t === "F") args.push(false);
    else if (t === "N" || t === "I") { /* no payload */ }
    else return null;
  }
  return { address: addr.s, args };
}

module.exports = { encode, decode };
