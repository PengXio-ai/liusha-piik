#!/usr/bin/env node
/*
 * WebSocket 协议层一致性检查（握手 + 组帧）
 *
 * 为什么要有它：
 *   - 握手的 Sec-WebSocket-Accept 依赖 SHA-1，而 ArkTS 的
 *     cryptoFramework.createMd('SHA1') 在编译期被告警「not supported on all devices」，
 *     所以 PiikWs.ets 里带了一份纯位运算兜底。纯位运算最典型的坑是
 *     「编译通过、算错一位」，真机上的表现是「所有浏览器都连不上」。
 *   - 组帧是每帧都要走的热路径，头长度 126/127 两个分界点写错，
 *     表现是「小图能看、1080p 一开就黑」。
 *
 * 做法：用哨兵注释从 .ets 里把函数原样抠出来，去掉类型标注后在 Node 里执行，
 * 拿 Node 内置 crypto 与手写字节布局做权威参照。这样测的是**真实实现**，
 * 不是一份平行抄写。
 *
 * 用法：node tools/check-ws.cjs
 */
'use strict';

const fs = require('fs');
const path = require('path');
const crypto = require('crypto');

const SRC = path.resolve(__dirname, '../piik-harmony/entry/src/main/ets/server/PiikWs.ets');
const GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11';
/** RFC 6455 §1.3 的官方样例 */
const SAMPLE_KEY = 'dGhlIHNhbXBsZSBub25jZQ==';
const SAMPLE_ACCEPT = 's3pPLMBiTxaQ9kYGzzhZRbK+xOo=';

let fail = 0;
function ok(cond, name, detail) {
  console.log(`${cond ? 'PASS' : 'FAIL'} ${name}${detail ? '  ' + detail : ''}`);
  if (!cond) { fail++; }
}

const src = fs.readFileSync(SRC, 'utf8');

/** 抠哨兵区段 → 去类型 → 当 JS 执行，返回指定符号 */
function extract(begin, end, symbol) {
  const re = new RegExp(`/\\* ${begin} \\*/([\\s\\S]*?)/\\* ${end} \\*/`);
  const m = re.exec(src);
  if (m === null) {
    ok(false, `PiikWs.ets 里找不到 ${begin}/${end} 区段`);
    process.exit(1);
  }
  const js = m[1]
    .replace(/export function/g, 'function')
    .replace(/:\s*Uint8Array/g, '')
    .replace(/:\s*number\[\]/g, '')
    .replace(/:\s*number/g, '')
    .replace(/<number>/g, '');
  return new Function(`${js}; return ${symbol};`)();
}

// ==================== 1. SHA-1 兜底 ====================
const sha1Raw = extract('SHA1-BEGIN', 'SHA1-END', 'sha1Raw');
const hex = (u8) => Array.from(u8).map((b) => b.toString(16).padStart(2, '0')).join('');
const bytes = (s) => new Uint8Array(Buffer.from(s, 'utf8'));
const ref = (s) => crypto.createHash('sha1').update(s).digest('hex');

for (const c of ['', 'a', 'abc', 'message digest', SAMPLE_KEY + GUID]) {
  const got = hex(sha1Raw(bytes(c)));
  const want = ref(c);
  ok(got === want, `SHA1 len=${c.length}`, got === want ? '' : `got=${got} want=${want}`);
}
// 0..130 覆盖 55/56/63/64/119/120 这些 padding 临界点
let sweep = 0;
for (let n = 0; n <= 130; n++) {
  const s = 'x'.repeat(n);
  if (hex(sha1Raw(bytes(s))) === ref(s)) { sweep++; }
}
ok(sweep === 131, 'SHA1 长度 0..130 全通过（padding 临界点）', `${sweep}/131`);

const accept = Buffer.from(sha1Raw(bytes(SAMPLE_KEY + GUID))).toString('base64');
ok(accept === SAMPLE_ACCEPT, 'RFC 6455 官方 accept 样例', accept);

// ==================== 2. 组帧 ====================
const encodeFrame = extract('WSFRAME-BEGIN', 'WSFRAME-END', 'encodeFrame');
const OP_BIN = 0x2;
const OP_TEXT = 0x1;

function checkFrame(payload, lenBytes, name) {
  const f = encodeFrame(OP_BIN, payload);
  // 头：0x82 = FIN + binary
  const headOk = f[0] === 0x82;
  const totalOk = f.length === payload.length + 2 + (lenBytes === 0 ? 0 : (lenBytes === 2 ? 2 : 8));
  let lenOk = false;
  let off = 2;
  if (lenBytes === 0) {
    lenOk = f[1] === payload.length;
  } else if (lenBytes === 2) {
    lenOk = f[1] === 126 && f[2] === ((payload.length >>> 8) & 0xff) && f[3] === (payload.length & 0xff);
    off = 4;
  } else {
    lenOk = f[1] === 127 && f[2] === 0 && f[3] === 0 && f[4] === 0 && f[5] === 0 &&
      f[6] === 0 && f[7] === ((payload.length >>> 16) & 0xff);
    off = 10;
  }
  // 载荷必须原样落在头之后
  let payloadOk = true;
  for (let i = 0; i < payload.length; i++) {
    if (f[off + i] !== payload[i]) { payloadOk = false; break; }
  }
  ok(headOk && totalOk && lenOk && payloadOk, name,
    `len=${payload.length} head=${f[0].toString(16)}/${f[1]} total=${f.length}`);
}

checkFrame(new Uint8Array([1, 2, 3, 4, 5]), 0, '组帧：5B（7 位长度）');
checkFrame(new Uint8Array(125).fill(7), 0, '组帧：125B（7 位上限）');
checkFrame(new Uint8Array(126).fill(7), 2, '组帧：126B（切到 16 位长度）');
checkFrame(new Uint8Array(200 * 1024).fill(7), 8, '组帧：200KB（JPEG 实际量级）');
checkFrame(new Uint8Array(65535).fill(7), 2, '组帧：65535B（16 位上限）');
checkFrame(new Uint8Array(65536).fill(7), 8, '组帧：65536B（切到 64 位长度）');

// 文本帧与二进制帧的 opcode 必须能区分
const tf = encodeFrame(OP_TEXT, bytes('{"t":"pong"}'));
ok(tf[0] === 0x81, '文本帧 opcode = 0x1', '0x' + tf[0].toString(16));

if (fail === 0) {
  console.log('=== WS 协议层检查全部通过 ===');
} else {
  console.log(`=== 存在 ${fail} 项失败 ===`);
  process.exit(1);
}
