/*
 * 基址改写单测（L0-1，12 例）
 *
 * 为什么这条能在 PC 上定生死：拓扑 A 下 shim 改错一个路径，
 * 表现是「页面能开、WS 永远连不上」，而真机每轮要人工装机 0.5~1 人日。
 *
 * 用法：node tools/test-net.cjs
 */
'use strict';

const path = require('path');
const net = require(path.join(__dirname, '..', 'piik-harmony', 'entry',
  'src', 'main', 'resources', 'rawfile', 'piik-net.js'));

const BASE = 'http://192.168.1.10:8787';
const cfgRaw = { base: BASE, pageProtocol: 'resource:' };
const cfgHttp = { base: BASE, pageProtocol: 'http:' };

let fail = 0;
function eq(name, got, want) {
  const ok = got === want;
  if (!ok) { fail++; }
  console.log(`${ok ? 'PASS' : 'FAIL'}  ${name}\n      got  ${got}${ok ? '' : `\n      want ${want}`}`);
}

console.log('=== Piik 基址改写单测 ===');

/* ---------- WebSocket ---------- */
eq('1  /signal（相对）', net.rewriteWs('/signal', cfgRaw), 'ws://192.168.1.10:8787/signal');
eq('2  resource://rawfile/signal（拓扑 A 的原始断点）',
  net.rewriteWs('resource://rawfile/signal', cfgRaw), 'ws://192.168.1.10:8787/signal');
eq('3  /signal 带查询串',
  net.rewriteWs('/signal?room=abc', cfgRaw), 'ws://192.168.1.10:8787/signal?room=abc');
eq('4  已是 ws:// 时不动',
  net.rewriteWs('ws://10.0.0.5:8787/signal', cfgRaw), 'ws://10.0.0.5:8787/signal');
eq('5  https 页面里 ws 必须升 wss',
  net.rewriteWs('/signal', { base: 'https://piik.local', pageProtocol: 'https:' }),
  'wss://piik.local/signal');

/* ---------- HTTP ---------- */
eq('6  /api/x（相对）', net.rewriteHttp('/api/x', cfgRaw), 'http://192.168.1.10:8787/api/x');
eq('7  resource://rawfile/api/x',
  net.rewriteHttp('resource://rawfile/api/x', cfgRaw), 'http://192.168.1.10:8787/api/x');
eq('8  相对路径无前导斜杠', net.rewriteHttp('api/x', cfgRaw), 'http://192.168.1.10:8787/api/x');
eq('9  data: 不可改写', net.rewriteHttp('data:image/png;base64,AA', cfgRaw), 'data:image/png;base64,AA');
eq('10 blob: 不可改写', net.rewriteHttp('blob:resource://x/y', cfgRaw), 'blob:resource://x/y');
eq('11 跨域绝对地址不动', net.rewriteHttp('https://cdn.example.com/a.js', cfgRaw), 'https://cdn.example.com/a.js');
eq('12 base 带子路径时不重复拼接',
  net.rewriteHttp('/api/x', { base: 'http://1.2.3.4:8787/piik', pageProtocol: 'resource:' }),
  'http://1.2.3.4:8787/piik/api/x');

/* ---------- 触发条件 ---------- */
eq('13 resource: 页面需要改写', net.needsRewrite({ pageProtocol: 'resource:' }), true);
eq('14 http: 同源页面不需要改写', net.needsRewrite({ pageProtocol: 'http:' }), false);
eq('15 forceBase 可强制打开', net.needsRewrite({ pageProtocol: 'http:', forceBase: true }), true);
eq('16 无 base 时原样返回', net.rewriteWs('/signal', { pageProtocol: 'resource:' }), '/signal');

/* ---------- 解析 ---------- */
const b = net.parseBase('192.168.1.10:8787');
eq('17 裸地址补 http', b.http, 'http://192.168.1.10:8787');
eq('18 裸地址推 ws', b.ws, 'ws://192.168.1.10:8787');
eq('19 https base 推 wss', net.parseBase('https://a.b').ws, 'wss://a.b');

console.log(`=== ${fail === 0 ? '全部通过' : fail + ' 项失败'} ===`);
process.exit(fail === 0 ? 0 : 1);
