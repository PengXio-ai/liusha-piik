# 屏幕获取功能移植说明

版本 2.6.13 · 参考源 `piik-probe` · 落地 `piik-harmony-app`

---

## 一、为什么需要这条新路径

当前 App 已有的 `screen_capture.cpp` 走的是 `OH_ENCODED_STREAM` + H.264，服务远程共享。它有一个结构性问题：**采集是否真的拿到了像素，在设备上无法验证**。

H.264 码流离开设备，画面只在对端可见。于是三种完全不同的故障在本地看起来一模一样：

| 真实原因    | 本地表现 |
| ------- | ---- |
| 平台没采到像素 | 远端黑屏 |
| 编码器没出流  | 远端黑屏 |
| 对端解不了   | 远端黑屏 |

探针的 `OH_ORIGINAL_STREAM` 路径把原始像素留在本地，正好补上这一环。两条路径**互补而非替代**：

|      | 已有 `screen_capture.cpp`      | 新增 `screen_preview.cpp`        |
| ---- | ---------------------------- | ------------------------------ |
| 数据类型 | `OH_ENCODED_STREAM`          | `OH_ORIGINAL_STREAM`           |
| 视频源  | `OH_VIDEO_SOURCE_SURFACE_ES` | `OH_VIDEO_SOURCE_SURFACE_RGBA` |
| 输出   | H.264 访问单元 → Go → WebRTC     | RGBA 原始帧 → PixelMap            |
| 用途   | 远程共享                         | 本地回显验证                         |



---

## 但是系统选择二、参考实现的六个关键要点

从 `piik-probe/entry/src/main/cpp/piik_capture.cpp`（719 行）提炼，全部已落地到新模块。

### 1. `videoSource` 必须是 `OH_VIDEO_SOURCE_SURFACE_RGBA`

探针注释记录了精确的错误码：传 `OH_VIDEO_SOURCE_SURFACE_YUV`（枚举值 0）时，`OH_AVScreenCapture_Init` 返回 `rc=2`，即 `AV_SCREEN_CAPTURE_ERR_INVALID_VAL`。这是 `Init` 阶段的静默拒绝，不报具体原因，只给一个数字。

```cpp
// screen_preview.cpp
config.videoInfo.videoCapInfo.videoSource = OH_VIDEO_SOURCE_SURFACE_RGBA;
```

### 2. 取像素的唯一路径是 `MapPlanes`

ArkTS 侧的 `AVScreenCaptureRecorder` 只能把画面写成 MP4 文件，拿不到帧。要拿内存里的原始像素，只有一条链路：

```
OH_AVScreenCapture_AcquireVideoBuffer
  → OH_NativeBuffer
  → OH_NativeBuffer_MapPlanes   （拿到 CPU 可读地址）
  → memcpy
  → OH_NativeBuffer_Unmap + OH_AVScreenCapture_ReleaseVideoBuffer
```

`Unmap` 和 `ReleaseVideoBuffer` 必须成对，漏掉前者会泄漏映射，漏掉后者会让采集队列得不到归还的缓冲而停止供帧。

### 3. `MapPlanes` 的 `planeCount` 是判定像素格式的唯一可靠依据

`OH_NativeBuffer_Config.format` 的字段序在不同版本间有过变动，但平面数是直接的证据：

- `planeCount == 1` → packed RGBA
- `planeCount >= 2` → YUV420SP（NV12）

探针只处理了单平面，多平面分支只打印一行 `multi-plane => YUV420SP` 就跳过。新模块补齐了 `Nv12ToRgba()`：把 NV12 当 RGBA 读会得到「灰底 + 竖彩条」，这个画面看起来像转换 bug，实际是布局判断错了，会把人引向错误的排查方向。

### 4. stride padding 必须逐行剥离

探针实测：3120 宽的画面，`stride=12544`，而 `width*4=12480`，每行多出 64 字节（对齐到 64 字节边界）。

后果分两种：

- 整块 `memcpy` 后当作紧凑布局 → 每行向右偏移 64 字节，画面**逐行斜切**
- 只拷贝 `width*4*height` → 丢掉 102,400 字节，**截断**

`FrameByteSize()` 用 `stride * height` 算真实长度，拷贝时按 `stride != width*4` 判断是否逐行剥 padding。

### 5. 显存映射是 non-cached，必须先整帧进缓存再做转换

探针注释记录：直接对映射区做逐像素 4 字节散读，吞吐约 3GB/s，一帧 3120×1600 的 RGBA→I420 实测 8691μs。先把整帧 `memcpy` 到普通内存（顺序读写，缓存友好），再在缓存里转换，可压到 3000μs 以内。

新模块的 `GrabFrame()` 遵循同一顺序：整帧拷贝 → 剥 padding → 转换/降采样。

### 6. 采集与转换必须在独立线程

ArkWeb 的 `onInterceptRequest` 是 UI 线程上的同步回调。在那里做 26MB 的帧转换必然卡 UI，表现为「页面突然卡死」而非「采集慢」。`PreviewLoop` 全程跑在 `std::thread` 上，只把结果写进受锁保护的共享缓冲区，UI 线程只做一次 `memcpy` 取走。

### 额外：探针踩过的 PixelMap 陷阱

`image.InitializationOptions.srcPixelFormat` 的**文档默认值是 `BGRA_8888`**，而采集缓冲是 `RGBA_8888`。不显式指定就会 R/B 互换——蓝按钮渲染成橙色，红按钮渲染成紫蓝。这个错误不报任何异常，画面结构完全正确，只是颜色全错，极易被误判为「转换矩阵写错了」。

---

## 三、当前项目对接的模块

### 新增文件

| 文件                                      | 职责                                                                                                                                              |
| --------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------- |
| `entry/src/main/cpp/screen_preview.h`   | 接口：`PreviewFrame`、`StartPreview`/`StopPreview`/`CopyPreview`/`PreviewStats`/`LastPreviewError`/`PreviewRunning`/`VideoStreamsActive`，加 4 个纯函数声明 |
| `entry/src/main/cpp/screen_preview.cpp` | 采集会话、`Nv12ToRgba`、`DownsampleRgba`、`GrabFrame`、`PreviewLoop`，570 行                                                                              |
| `entry/src/main/cpp/preview_math.cpp`   | 4 个纯函数的独立编译单元                                                                                                                                   |
| `entry/src/test/preview_math_test.cpp`  | 离线测试，60+ 断言                                                                                                                                     |

**为什么把纯函数单独拆一个文件**：`screen_preview.cpp` 引用了 `native_avscreen_capture.h`、`native_buffer.h`、`oh_display_manager.h`，这些头文件只存在于设备 SDK 里。与之同处一个编译单元的代码无法在构建机上编译，也就无法测试。而 stride 算错会斜切画面、矩阵算错会偏色，两者都不崩溃——恰恰是最需要脱离设备验证的部分。

### 修改文件

| 文件                             | 改动                                                                                                  |
| ------------------------------ | --------------------------------------------------------------------------------------------------- |
| `screen_capture.h` / `.cpp`    | 新增 `AnyVideoStreamActive()`，暴露「编码流是否正占着采集会话」                                                        |
| `CMakeLists.txt`               | 加 `screen_preview.cpp`、`preview_math.cpp`；链 `libnative_buffer.so`                                   |
| `napi_init.cpp`                | 新增 6 个导出：`previewStart`/`previewStop`/`previewFrame`/`previewStats`/`previewError`/`previewBlocked` |
| `types/libpiikhost/index.d.ts` | 同步 6 个声明 + `PiikPreviewFrame` 接口                                                                    |
| `PiikBridge.ets`               | 新增 6 个静态包装 + `PiikPreviewFrame` 接口                                                                  |
| `Index.ets`                    | 新增 `PreviewPanel()` 面板、`startPreview`/`stopPreview`/`tickPreview`/`refreshPreviewStats`，状态条加「预览」入口  |
| `AppScope/app.json5`           | 2.6.12 → 2.6.13                                                                                     |

### 必须在预览侧处理的一个冲突

`OH_AVScreenCapture` 在本平台上是**进程内单会话**。编码流 recorder 存活时，第二次 `Create + Init` 会被接受，但**永远不产 buffer**。

这个失败模式极具误导性：页面显示「采集无输出」，实际原因是「已被占用」。新模块的处理：

```cpp
// StartPreview 第一件事
if (VideoStreamsActive()) {
    g_stage = "blocked";
    g_lastError = "sharing owns the screen capture session";
    return -2;   // 不是 -1
}
```

返回值 `-2` 与普通失败 `-1` 分开，UI 据此显示「共享正在占用屏幕采集会话，需先停止共享」，而不是一句无信息量的「启动失败」。

---

## 四、如何验证

### 第 1 层：离线测试（无需设备）

```bash
cd /storage/Users/currentUser/WorkBuddy/piik
bash build-piik.sh
```

脚本第一步就编译并运行离线测试，覆盖：

| 函数                 | 覆盖内容                                                             |
| ------------------ | ---------------------------------------------------------------- |
| `EvenFloor`        | 偶数原样、奇数下取整、<2 钳到 2、负数、3120 实测值                                   |
| `DownsampleFactor` | 3120→780 得 4、2560→780 得 3、目标≥源返回 0、除零保护                          |
| `FrameByteSize`    | stride 12544 的真实值、紧凑布局、planeCount=0 回退、NV12 双平面、奇数高度多一行、退化维度返回 0 |
| `RgbaToI420`       | 黑/白/红/绿/蓝五色的 YUV 精确值、padded stride 不串行、6 种拒绝条件                   |

关键断言用的是**独立期望值**，不是「未崩溃」：

```
黑   Y=16  U=128 V=128    （有限范围下界，不是 0）
白   Y=235 U=128 V=128    （有限范围上界，不是 255）
红   Y=82  U=90  V=240
蓝   Y=41  U=240 V=110    （镜像红，专抓 R/B 互换）
绿   Y=144 U=54  V=34
```

> 这组值实现时曾经写错（红 81、绿 145），测试**当场报了 4 个 FAIL**。用 libyuv 的整数式 `(66r+129g+25b+0x1080)>>8` 逐项复核后确认是实现正确、期望值错，修正后全通过。这说明断言确实有区分力——如果测试只写「跑通不崩」，这个偏差永远不会被发现。

期望通过输出：

```
OK preview_math: all assertions passed
```

### 第 2 层：产物校验（无需设备）

`build-piik.sh` 会自动完成：

1. **版本**：`versionName=2.6.13 versionCode=2006013`
2. **原生符号**：`StartPreview`/`StopPreview`/`CopyPreview`/`PreviewStats`/`LastPreviewError`/`VideoStreamsActive`/`EvenFloor`/`DownsampleFactor`/`FrameByteSize`/`RgbaToI420` 全部在 `libpiikhost.so` 中导出
3. **链接依赖**：`libnative_buffer.so`（`MapPlanes` 来源）、`libnative_avscreen_capture.so` 已链入
4. **ArkTS 标记**：`屏幕预览`、`采集统计`、`previewStart`、`srcPixelFormat` 等全部存在于 `modules.abc`

> 校验 `modules.abc` 内的中文串必须按 UTF-8 字节搜（Python `in`），不能用 `strings`——`strings` 默认不识别多字节 UTF-8，会把所有中文字符串都漏掉。

### 第 3 层：设备实测

```bash
hdc install -r entry/build/default/outputs/default/entry-default-signed.hap
```

**正常路径**：

1. 启动 App，等状态条出现
2. 点状态条「预览」→ 面板弹出
3. 点「启动」→ 授权弹窗（系统承担，App 无需声明 `CAPTURE_SCREEN` 权限）
4. 面板内应出现实时屏幕画面，约 3~15fps
5. 统计行形如：`running 3120x1600->780x400 frames=42 fps=14.7 first=210ms miss=0 layout=rgba`

**逐项判读**：

| 现象                        | 含义                         | 处理                           |
| ------------------------- | -------------------------- | ---------------------------- |
| 画面正常、`layout=rgba`        | 平台侧采集完全正常                  | 若共享仍黑屏，故障在编码或对端              |
| 画面正常、`layout=nv12`        | 设备回 NV12，走了补齐的转换分支         | 正常，说明 `Nv12ToRgba` 生效        |
| `layout=nv12` 且画面灰底 + 竖彩条 | NV12 当 RGBA 读了             | 布局判断有 bug                    |
| `frames=0`、绿点转琥珀          | 启动了但平台没给 buffer            | 看 `err=`；多为系统对话框未确认          |
| `blocked` + 「共享正在占用」      | 编码流占着会话                    | 先停共享；这是设计行为                  |
| 画面斜切                      | stride 未剥离                 | `FrameByteSize`/逐行拷贝有问题      |
| 画面正常但颜色全错（蓝变橙）            | `srcPixelFormat` 未显式指定     | 检查 `tickPreview` 的 `options` |
| `miss` 持续增长               | `AcquireVideoBuffer` 频繁返回空 | 采集节流，属正常波动                   |

**旁证手段**：`hdc shell hilog | grep PiikPreview`，日志域 `0xFF10`，会打印启动参数、每帧耗时、失败步骤。

---

## 五、构建环境的一个坑

第一次构建卡在 `SignHap`，报：

```
Error Code: 00308018  Too many trash name conflicts
```

**原因**：沙箱的 `rm` 拦截器把删除转发到 freedesktop 回收站，hvigor 每次签名都会删一次 `signConfigCheckJson.json`。累计 999 次后，回收站里已有 `signConfigCheckJson.json.999`，shim 的 `nextName()` 到 `i > 1000` 就抛错。此时 HAP 其实**已经打包完成**，只在最后签名一步失败，看起来像打包坏了。

**处理**：不动你的个人回收站（那里有 13,202 项），改为给构建单独指定一个 `XDG_DATA_HOME`：

```bash
export XDG_DATA_HOME=/storage/Users/currentUser/WorkBuddy/piik/.build-trash
```

`build-piik.sh` 已内置这一行。同时脚本把测试二进制放在 `piik-harmony-app/.exectest/` 而不是 `/tmp`——`/tmp` 在这台机器上是 `noexec` 挂载，放那里会得到 `EACCES` 而不是运行结果。

---

## 六、当前状态

| 项        | 状态                                          |
| -------- | ------------------------------------------- |
| 离线测试     | 全部通过                                        |
| C++ 编译   | 通过，无 error                                  |
| ArkTS 编译 | 通过（仅原有 `px2vp`/`getContext` deprecation 警告） |
| 签名打包     | 通过，49MB                                     |
| 产物符号校验   | 10/10 通过                                    |
| 设备实测     | **未执行**                                     |

未执行设备实测说明：本次工作在无设备连接的环境完成，第 3 层验证需要真机。逻辑与算术层面已由离线测试锁定，构建完整性已由产物校验锁定，但「画面是否真的出来」只能上机确认。
