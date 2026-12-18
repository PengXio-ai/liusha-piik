# 流沙 Piik · HarmonyOS 客户端

<p align="center">
  <a href="./LICENSE"><img src="https://img.shields.io/badge/license-MIT-36564f?style=flat-square" alt="MIT 许可"></a>
  <img src="https://img.shields.io/badge/HarmonyOS-API%2026-36564f?style=flat-square" alt="HarmonyOS API 26">
  <img src="https://img.shields.io/badge/ArkTS-8589%20lines-36564f?style=flat-square" alt="ArkTS">
</p>

Piik 的鸿蒙化实现：把 [Piik](https://github.com/TNTcraftHIM/Piik) 的私密屏幕共享能力带到 HarmonyOS NEXT。用 ArkWeb 承载 Web UI，用原生 `OH_AVScreenCapture` 采集画面，用 Go 运行时做信令与媒体边缘，用 WebRTC 把画面 P2P 送出去。

<p align="center"><strong>本项目是衍生作品，不是上游官方发布。</strong></p>

---

## 与上游的关系

| 项 | 说明 |
|---|---|
| 上游 | [TNTcraftHIM/Piik](https://github.com/TNTcraftHIM/Piik)，MIT |
| 本仓 | 上游源码快照 + 鸿蒙端外壳，作为一个可完整构建的整体发布 |
| 上游改动 | 主要是鸿蒙适配所需的最小侵入改动，见 `piik-src/docs/harmony/` |
| 许可 | 继承 MIT。上游版权声明保留于 `piik-src/LICENSE` |

上游本身不提供 HarmonyOS 版本。本仓新增的是 `piik-harmony-app/`（ArkTS/C++ 外壳）与 `piik-src/mobile/harmonycore/`（把 Go 运行时编成鸿蒙可加载的 `.so`）。

---

## 目录结构

```
.
├── piik-harmony-app/          # 鸿蒙端外壳（本项目的主要工作）
│   ├── AppScope/              # 应用级配置：包名、版本、图标
│   └── entry/src/main/
│       ├── ets/
│       │   ├── pages/Index.ets        # 单一宿主页面，承载 ArkWeb
│       │   ├── piik/PiikBridge.ets    # 原生模块的 ArkTS 门面
│       │   ├── piik/PiikTheme.ets     # 设计令牌：间距、圆角、控件高度
│       │   ├── web/WebScripts.ets     # 注入 Web 侧的脚本
│       │   └── view/sheet/            # 设置面板分页（连接/诊断/支持/关于）
│       └── cpp/
│           ├── screen_capture.cpp     # OH_AVScreenCapture，编码模式 H.264
│           ├── video_encoder.cpp      # 硬件编码器封装
│           ├── audio_capture.cpp      # 解说麦克风
│           └── napi_init.cpp          # NAPI 入口与事件派发
├── piik-src/                  # 上游源码（Go 服务端 + React Web 端）
│   ├── src/client/            # 浏览器端 WebRTC 逻辑
│   ├── internal/              # Go：信令、媒体边缘、原生桥接
│   ├── mobile/                # 移动端桥接层，含鸿蒙 core 入口
│   └── docs/harmony/          # 鸿蒙移植文档
└── outputs/                   # 分析与优化报告（HTML）
```

---

## 构建

三步缺一不可。**这是最容易踩坑的地方**：`build-piik.sh` 只复制现成的 `.so`，不会重编 Go；Web 资源是通过 `go:embed` 编进 `libpiikcore.so` 的，所以顺序必须是 Web → Go → HAP。

```bash
# 1. 构建 Web 资源
cd piik-src
npm ci
npm run build:web

# 2. 交叉编译 Go 运行时，产出 libpiikcore.so
cd ..
bash .toolchain/build-core.sh

# 3. 打 HAP
bash build-piik.sh
```

产物落在 `piik-harmony-app/entry/build/default/outputs/default/entry-default-signed.hap`。

验证 Web 改动确实进了产物：

```bash
unzip -p <hap> libs/arm64-v8a/libpiikcore.so | grep -c jitterBufferTarget
```

### 环境要求

| 组件 | 版本 |
|---|---|
| HarmonyOS SDK | 26.0.0（`compatibleSdkVersion` / `targetSdkVersion` 均为 26） |
| Node.js | >= 24 且 < 27 |
| Go | 见 `piik-src/go.mod` |

### 本机（鸿蒙 PC）已知的两个构建坑

1. **`lightningcss` 没有鸿蒙平台包**。Vite 8 默认用它压 CSS，在鸿蒙上会因缺少原生绑定而失败。临时绕过：
   ```bash
   ./node_modules/.bin/vite build --config /tmp/vite.override.mjs  # 其中 cssMinify: false
   ```
2. **`.node` 原生模块需要 ELF 签名才能加载**。`@rolldown/binding-openharmony-arm64` 装好后直接 `require` 会失败，需自签：
   ```bash
   binary-sign-tool sign -inFile <x>.node -outFile <x>-signed.node -selfSign 1
   ```

---

## 架构要点

**三条独立连接**，不要混淆：

| 通道 | 用途 | 协议 |
|---|---|---|
| 房间信令 | 加入房间、交换 SDP/ICE | `wss://<site>/signal` |
| 本地控制 | 原生侧遥控 Web 页面 | `ws://127.0.0.1:39721-39730` |
| 媒体 | 画面与声音 | WebRTC SRTP/UDP |

loopback 控制服务**不承载画面**。媒体走 P2P（Pion，STUN-only，无 TURN）。

**设备内还有第二个 loopback 跳**：App 作接收端时，原生侧用 `127.0.0.1` UDP 把 RTP 再喂回页面的 `RTCPeerConnection`。这导致该连接测出的 RTT 恒为 0——因此 `native-viewer-peer.ts` 把 `rttMs`/`jitterMs` 置 null 是**正确**的，真实网络指标来自 Go 侧每 2 秒推送的 `edge-quality` 事件。

---

## 阅读顺序

初次接触建议按此顺序：

1. `piik-src/docs/harmony/ARCHITECTURE.md` — 整体分层
2. `piik-src/docs/harmony/BUILD.md` — 构建细节
3. `piik-src/docs/harmony/POC.md` — 移植验证记录
4. `piik-harmony-app/README.md` — 外壳各文件职责

---

## 已知限制

- **仅 debug 签名可本地安装**。release 签名走 AppGallery，profile 不含设备 UDID，`hdc install` 会被拒。
- **抖动缓冲参数未在真机确认生效档位**。代码按 `jitterBufferTarget` → `playoutDelayHint` → 内核默认三级降级，但 ArkWeb 实际支持到哪一级需要一次完整的双端媒体连接才能验证。
- **端到端延迟埋点尚未实现**。采集/编码/发送/渲染各段没有统一时间戳，延迟优化只能靠区间推算。

---

## 许可

MIT，见 [LICENSE](./LICENSE)。上游版权归 TNTcraftHIM 与 Piik 贡献者所有。
