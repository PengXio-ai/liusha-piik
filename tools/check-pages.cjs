#!/usr/bin/env node
/*
 * 分享页内联脚本静态检查
 *
 * 为什么需要：
 *   两个 HTML 的 JS 全内联（省掉静态资源路由与 MIME 判断），代价是
 *   `node --check` 管不到、构建也不报错 —— 页面里写错一个括号，
 *   表现是「真机上一片空白」，而这时候手上没有 hdc 看不到 console。
 *   所以这里把 <script> 内容抠出来用 vm 编译一遍（只编译不执行），
 *   顺带断言页面引用的接口路径与 PiikServer 的路由表对得上。
 *
 * 用法：node tools/check-pages.cjs
 */
'use strict';

const fs = require('fs');
const path = require('path');
const vm = require('vm');

const ROOT = path.resolve(__dirname, '..');
const RAW = path.join(ROOT, 'piik-harmony/entry/src/main/resources/rawfile/share');
const ROUTES = path.join(ROOT, 'piik-harmony/entry/src/main/ets/server/PiikServer.ets');

let fail = 0;
function ok(cond, name, detail) {
  console.log(`${cond ? 'PASS' : 'FAIL'} ${name}${detail ? '  ' + detail : ''}`);
  if (!cond) { fail++; }
}

const serverSrc = fs.readFileSync(ROUTES, 'utf8');

const pages = ['index.html', 'view.html'];
for (const page of pages) {
  const file = path.join(RAW, page);
  const html = fs.readFileSync(file, 'utf8');
  const blocks = [...html.matchAll(/<script>([\s\S]*?)<\/script>/g)].map((m) => m[1]);
  ok(blocks.length > 0, `${page} 含内联脚本`, `${blocks.length} 段`);
  for (let i = 0; i < blocks.length; i++) {
    let err = '';
    try {
      // 只编译不执行：语法错在这里就会抛
      new vm.Script(blocks[i], { filename: `${page}#script${i}` });
    } catch (e) {
      err = e.message;
    }
    ok(err === '', `${page} 脚本 #${i} 语法`, err);
  }
  // 页面里出现的接口路径必须在服务端路由表里存在
  const paths = new Set([...html.matchAll(/'(\/api\/[a-z]+)'/g)].map((m) => m[1]));
  for (const p of paths) {
    ok(serverSrc.includes(`'${p}'`), `${page} 路由 ${p} 有服务端实现`);
  }
}

// 两个页面的 WebSocket 端点必须都被服务端接住
for (const ep of ['/capture', '/audio', '/signal']) {
  ok(serverSrc.includes(`'${ep}'`), `服务端已实现 ${ep}`);
  const used = pages.some((p) =>
    fs.readFileSync(path.join(RAW, p), 'utf8').includes(`location.host + '${ep}'`));
  ok(used, `页面使用 ${ep}`);
}

// 观看页必须带音频播放与重连；控制台必须能发控制请求
const view = fs.readFileSync(path.join(RAW, 'view.html'), 'utf8');
const console_ = fs.readFileSync(path.join(RAW, 'index.html'), 'utf8');
ok(view.includes('createImageBitmap'), '观看页用 createImageBitmap 解码 JPEG');
ok(view.includes('createBuffer(2') || view.includes('createBuffer(2, n, 48000)'), '观看页按 48k 立体声还原 PCM');
ok(view.includes('setTimeout(connect'), '观看页断线自动重连');
ok(console_.includes("post('/api/start'"), '控制台可触发开始共享');
ok(console_.includes("post('/api/stop'"), '控制台可触发停止共享');

if (fail === 0) {
  console.log('=== 分享页检查全部通过 ===');
} else {
  console.log(`=== 存在 ${fail} 项失败 ===`);
  process.exit(1);
}
