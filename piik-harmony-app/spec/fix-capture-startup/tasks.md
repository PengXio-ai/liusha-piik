---
description: "Task list for 修复屏幕/音频采集启动失败与无数据"
---

# Tasks: 修复屏幕/音频采集启动失败与无数据

**Input**: Design documents from `spec/fix-capture-startup/`
**Prerequisites**: `plan.md`（D1–D7 决策）、`spec.md`（US1–US3、FR-001~FR-012）

**Tests**: 本特性未要求 TDD，但 `plan.md` 的「离线可测边界」明确要求：会静默产生错误结论的纯逻辑必须拆为独立编译单元并接入既有离线测试链路。因此下方测试任务为**计划强制项**，非可选补充。

**Organization**: 按用户故事分组，每个故事可独立完成与独立验证。

## Format: `[ID] [P?] [Story] Description`

- **[P]**: 可并行（不同文件、且不依赖未完成任务）
- **[Story]**: 所属用户故事（US1 / US2 / US3）
- 每个任务均给出确切文件路径

## Path Conventions

本特性位于既有工程 `piik-harmony-app/` 内，沿用其现有结构：

- ArkTS：`entry/src/main/ets/{entryability,pages,piik}/`
- 原生：`entry/src/main/cpp/`
- NAPI 契约：`entry/src/main/cpp/types/libpiikhost/index.d.ts`
- 离线单测：`entry/src/test/`
- 构建入口：`piik/build-piik.sh`（位于工程父目录）

---

## Phase 1: Setup (Shared Infrastructure)

**Purpose**: 建立改动前基线，锁定不可变前提

- [X] T001 跑通基线构建并记录结果：执行 `bash piik/build-piik.sh`，确认现有 2 个离线单测通过、hvigor 产出 HAP，保存改动前基线（失败则先修复构建环境再继续）— `piik/build-piik.sh`
- [X] T002 [P] 核对并**保持**权限集合不变：`entry/src/main/module.json5` 只含 `INTERNET` / `GET_NETWORK_INFO` / `MICROPHONE` / `CAMERA`，确认未出现屏幕采集受限权限（D1），不改动该文件语义 — `entry/src/main/module.json5`

---

## Phase 2: Foundational (Blocking Prerequisites)

**Purpose**: 诊断模型、纯逻辑单元与导出通道。**US1–US3 全部依赖本阶段**

**⚠️ CRITICAL**: 本阶段完成前，任何用户故事任务都不得开始

- [X] T003 [P] 新增纯逻辑单元接口声明：候选序列编排、丢弃归类聚合、诊断字符串组装、显示与帧尺寸同源选择 — `entry/src/main/cpp/capture_plan.h`
- [X] T004 [P] 实现上述纯逻辑单元（不依赖设备头文件的纯函数，便于离线编译）— `entry/src/main/cpp/capture_plan.cpp`
- [X] T005 [P] 新增离线单测，含关键期望值断言：「已启动但零帧」不得被判为「启动失败」、「用户取消」不得被判为「平台拒绝」 — `entry/src/test/capture_plan_test.cpp`
- [X] T006 将新增单测接入构建脚本既有离线步骤（否则等于没测）— `piik/build-piik.sh`
- [X] T007 [P] 追加 5 个导出声明：`captureAttemptLog` / `captureDropStats` / `captureDisplayInfo` / `consentOutcome` / `micDiagnostics` — `entry/src/main/cpp/types/libpiikhost/index.d.ts`
- [X] T008 注册上述 5 个导出到属性表并桥接至访问器；**必须与 T007 逐项同名同序**（depends on T007）— `entry/src/main/cpp/napi_init.cpp`
- [X] T009 [P] 追加 5 个包装方法，统一 try/catch 兜底返回空串，风格与既有同类方法一致 — `entry/src/main/ets/piik/PiikBridge.ets`
- [X] T010 新增诊断状态容器与读取访问器：`CaptureAttempt` 序列、`DropTally`（四类）、`CaptureDisplayContext`、`ConsentOutcome`；读取不得阻塞采集线程 — `entry/src/main/cpp/screen_capture.cpp`
- [X] T011 [P] 新增 `MicStage` 状态记录与读取访问器（阶段、权限授予、返回码、是否已见回调）— `entry/src/main/cpp/audio_capture.cpp`

**Checkpoint**: 诊断容器可读、导出可调用、纯逻辑单测已接入构建脚本 —— 用户故事可开始

---

## Phase 3: User Story 1 - 共享启动要么成功、要么给出可定位的失败原因 (Priority: P1) 🎯 MVP

**Goal**: 采集真正启动并把可解码画面送到远端；做不到时界面立刻给出「阶段 + 平台错误码 + 当次生效配置」，且用户取消授权被呈现为独立结论而非失败。

**Independent Test**: 在真机启动一次共享——要么状态条显示已启动且帧数增长，要么显示三元组；取消授权时显示「用户取消授权」而非错误码。

- [X] T012 [US1] 重排音源候选序列：把「合法音源枚举 + 显式关闭麦克风」置于首位，无效音源枚举降为末位兜底（D2）— `entry/src/main/cpp/screen_capture.cpp`
- [X] T013 [US1] 使采集配置的显示编号与帧尺寸收敛所用显示**同源**，并把使用的显示编号/面板尺寸/最终帧尺寸写入 `CaptureDisplayContext`（D3）— `entry/src/main/cpp/screen_capture.cpp`
- [X] T014 [US1] 新增公告前关键帧**有界缓冲**（帧数与字节数双上限），公告完成后自缓冲内关键帧起按序转发；参数集缓存仅在关键帧实际转发后清空（D4）— `entry/src/main/cpp/screen_capture.cpp`
- [X] T015 [US1] 授权结果归类为独立终态：用户取消/授权被拒**不得**写入「最近采集失败原因」，且该类失败**短路**候选重试，避免连续重复弹窗（D7）— `entry/src/main/cpp/screen_capture.cpp`
- [X] T016 [US1] 保证任一启动失败路径都齐备三元组：阶段 + 平台错误码 + 当次生效配置摘要，缺一视为未完成（FR-003）— `entry/src/main/cpp/screen_capture.cpp`
- [X] T017 [US1] 界面呈现三元组与「用户取消授权」独立措辞，与「平台拒绝」文本必须不同（FR-011、SC-002）— `entry/src/main/ets/pages/Index.ets`
- [X] T018 [US1] 补断言：授权被拒短路后不再产生新尝试条目；三元组三项均非空（depends on T015、T016）— `entry/src/test/capture_plan_test.cpp`

**Checkpoint**: US1 可独立验收——启动成功有画面，失败有可定位结论，取消有独立措辞

---

## Phase 4: User Story 2 - 区分「从未启动」与「启动了但无数据」，并看到音源阶梯结果 (Priority: P2)

**Goal**: 界面可读出逐次音源尝试的接受/拒绝与最终生效配置；并能区分「会话没建立」与「会话建立了但无编码数据」，且丢弃帧有归类。

**Independent Test**: 启动共享后读取统计——能看到逐次尝试结果与生效配置；制造「已建立但零帧」时措辞与「从未建立」不同。

- [X] T019 [US2] 使每次候选尝试**独立留存**（不再被覆盖为最后一次），并标注最终生效候选（FR-006）— `entry/src/main/cpp/screen_capture.cpp`
- [X] T020 [US2] 实现四类丢弃计数：格式尚未公告 / 等待首个关键帧 / 选择器遮挡 / 缓冲溢出，并输出为 `captureDropStats` 快照（FR-005）— `entry/src/main/cpp/screen_capture.cpp`
- [X] T021 [US2] 区分 `started-silent`（已建立、零帧）与 `failed`（从未建立）两种状态，分别给出帧计数与首帧延迟（FR-004）— `entry/src/main/cpp/screen_capture.cpp`
- [X] T022 [US2] 界面呈现阶梯结果、丢弃归类、「已启动但无数据」措辞，三者与失败措辞互不相同（SC-001、SC-002）— `entry/src/main/ets/pages/Index.ets`
- [X] T023 [US2] 补断言：丢弃归类聚合正确、`started-silent` 与 `failed` 判定互斥（depends on T020、T021）— `entry/src/test/capture_plan_test.cpp`

**Checkpoint**: US1 与 US2 均可独立验收——「无数据」不再与「启动失败」混淆

---

## Phase 5: User Story 3 - 麦克风解说采集同样可归因 (Priority: P3)

**Goal**: 麦克风采集不到声音时，界面能说明是权限未授予、平台拒绝启动（带码）、还是启动后无任何回调。

**Independent Test**: 未授予麦克风权限时开启解说，界面给出「权限未授予」这一明确结论与授权入口。

- [X] T024 [US3] 记录麦克风三分支：权限授予状态 / 启动返回码 / 是否收到过音频回调，并输出为 `micDiagnostics`（FR-007）— `entry/src/main/cpp/audio_capture.cpp`
- [X] T025 [US3] 界面呈现麦克风失败归类，权限未授予时给出权限状态与授权入口，不得只显示泛化失败 — `entry/src/main/ets/pages/Index.ets`
- [X] T026 [US3] 补断言：三分支归类互斥，且「已启动无回调」不得被判为「启动被拒」（depends on T024）— `entry/src/test/capture_plan_test.cpp`

**Checkpoint**: US3 可独立验收；三个用户故事均已可独立验证

---

## Phase 6: Polish & Cross-Cutting Concerns

**Purpose**: 收口一致性、回归防护与交付说明

- [X] T027 [P] 统一诊断字符串格式与长度上限，保证状态条单行不溢出，完整内容交由既有日志面板承载 — `entry/src/main/ets/pages/Index.ets`
- [X] T028 清理与实际行为矛盾的注释（例如「取消授权不是错误」却写入失败原因），使注释与实现一致 — `entry/src/main/cpp/screen_capture.cpp`
- [X] T029 [P] 回归核对：事件编号 1–14 的含义与顺序未变、既有导出（`lastCaptureError` / `captureStats` / `pickerPending` / `presentPicker` / 各 `preview*`）签名与语义未变（FR-009、FR-010）— `entry/src/main/cpp/napi_init.cpp`
- [X] T030 [P] 更新交付说明，列出必须由真机回答的两个问题：编码流是否接受无效音源枚举（D2）、多显示下显示编号是否需跟随默认显示（D3）— `README.md`

---

## Phase 7: Verification

<!-- verification_scope: build-only -->

**Purpose**: 构建与部署验证（本会话定为仅运行验证，不含 UI 验证）

- [X] T031 运行构建并修复所有编译错误：执行 `bash piik/build-piik.sh`（含离线单测 + hvigor `assembleHap`），迭代「修复 → 重建」直至成功
  - 结果：**通过**。2/10 次构建（第 2 次为删除 `entry/build`、`entry/.cxx` 后的全量重建，32 tasks executed），`BUILD SUCCESSFUL`，产物 `entry/build/default/outputs/default/entry-default-signed.hap`（51,884,869 B）。3 组离线单测全通过、17 组原生符号校验 ok、`arkts_check` 不可用改以 hvigor `CompileArkTS` 等价替代
- [ ] T032 部署应用到设备（执行 `devecocli run --skip-build`）；若本会话无可用设备，如实记录为未执行，不得标记为通过
  - 结果：**未执行**。`devecocli device list` 原生断言失败（Signal 5 core dumped, EXIT=133），`hdc list targets` 恒为空。**不计为通过**

---

## Dependencies & Execution Order

### Phase Dependencies

- **Setup (Phase 1)**: 无依赖，可立即开始
- **Foundational (Phase 2)**: 依赖 Setup 完成 —— **阻塞全部用户故事**
- **User Stories (Phase 3–5)**: 均依赖 Foundational 完成；彼此可并行（若人力允许），亦可按 P1 → P2 → P3 顺序推进
- **Polish (Phase 6)**: 依赖所选用户故事全部完成
- **Verification (Phase 7)**: 依赖 Polish 完成

### User Story Dependencies

- **User Story 1 (P1)**: Foundational 完成后即可开始，不依赖其他故事
- **User Story 2 (P2)**: Foundational 完成后即可开始；与 US1 同改 `screen_capture.cpp`，实操上建议在 US1 之后串行
- **User Story 3 (P3)**: Foundational 完成后即可开始；主要改动 `audio_capture.cpp`，与 US1/US2 无文件冲突

### Within Each User Story

- 模型/状态容器先于业务逻辑
- 原生侧逻辑先于界面呈现
- 核心实现先于断言补充
- 每个故事完成即独立验收，通过后再进入下一优先级

### Parallel Opportunities

- Setup 中标记 [P] 的任务可并行
- Foundational 中标记 [P] 的任务可并行（T007→T008 为串行依赖）
- Foundational 完成后，US3 可与 US1/US2 并行（不同文件）
- Polish 中标记 [P] 的任务可并行

### 📊 Dependency Graph

```mermaid
graph TD
    T001[T001 基线构建] --> T003
    T002[T002 权限集合核对] --> T012
    T003[T003 capture_plan.h] --> T004
    T004[T004 capture_plan.cpp] --> T005
    T005[T005 离线单测新增] --> T006
    T006[T006 接入构建脚本] --> T031
    T007[T007 d.ts 追加声明] --> T008
    T008[T008 napi 注册导出] --> T009
    T009[T009 PiikBridge 包装] --> T017
    T010[T010 诊断容器] --> T016
    T011[T011 MicStage 访问器] --> T024
    T012[T012 候选序列重排] --> T019
    T013[T013 显示同源] --> T016
    T014[T014 关键帧有界缓冲] --> T020
    T015[T015 授权归类短路] --> T018
    T016[T016 三元组齐备] --> T017
    T017[T017 界面三元组/取消措辞] --> T022
    T018[T018 断言-短路与三元组] --> T022
    T019[T019 逐次尝试留存] --> T022
    T020[T020 四类丢弃计数] --> T023
    T021[T021 started-silent 区分] --> T023
    T022[T022 界面阶梯与丢弃归类] --> T027
    T023[T023 断言-丢弃与状态互斥] --> T027
    T024[T024 麦克风三分支] --> T025
    T025[T025 界面麦克风归类] --> T026
    T026[T026 断言-麦克风归类] --> T027
    T027[T027 诊断格式收口] --> T028
    T028[T028 注释一致性] --> T029
    T029[T029 回归核对] --> T031
    T030[T030 交付说明] --> T031
    T031[T031 构建验证] --> T032
```

### ⚡ Parallel Execution Guide

| Phase | Tasks | Required Files | Execution Notes |
|---|---|---|---|
| Setup | T001、T002 | `piik/build-piik.sh`、`entry/src/main/module.json5` | 文件不冲突可并行，但 T001 占用构建目录，勿与其他构建并发 |
| Foundational | T003、T004 | `capture_plan.h`、`capture_plan.cpp` | 头与实现可分头起草；T004 未完成前 T005 无法编译 |
| Foundational | T007、T009、T011 | `index.d.ts`、`PiikBridge.ets`、`audio_capture.cpp` | 三者文件不同可并行；T008 必须等 T007 完成 |
| Foundational | T010 | `screen_capture.cpp` | 与 T011 分属不同文件，可并行 |
| US1 | T012–T016 | 均为 `screen_capture.cpp` | **串行**：同一文件，禁止并行以免冲突 |
| US1 | T017 | `pages/Index.ets` | 与 T012–T016 文件不同，可在原生侧完成后并行 |
| US2 | T019–T021 | 均为 `screen_capture.cpp` | **串行**；须排在 US1 同文件任务之后 |
| US2 | T022 | `pages/Index.ets` | 须等 T017 完成，同文件串行 |
| US3 | T024 | `audio_capture.cpp` | 与 `screen_capture.cpp` 改动无冲突，可与 US1/US2 并行 |
| US3 | T025 | `pages/Index.ets` | 须等 T022，同文件串行 |
| Polish | T027、T029、T030 | `Index.ets`、`napi_init.cpp`、`README.md` | T029 与 T030 可并行；T027 独占 `Index.ets` |
| Verification | T031、T032 | 构建产物 | 严格串行，T032 依赖 T031 成功 |

---

## Parallel Example

```bash
# Foundational 阶段：三个不同文件的任务可同时推进
Task: "T007 在 index.d.ts 追加 5 个导出声明"
Task: "T009 在 PiikBridge.ets 追加 5 个包装方法"
Task: "T011 在 audio_capture.cpp 新增 MicStage 状态记录与读取访问器"

# US1 原生侧任务必须串行（同一文件 screen_capture.cpp）
Task: "T012 重排音源候选序列"
# 待 T012 完成后再启动 T013，依此类推至 T016
```

---

## Implementation Strategy

### MVP First (User Story 1 Only)

1. 完成 Phase 1 Setup → 基线可用
2. 完成 Phase 2 Foundational（阻塞全部故事）→ 诊断通道打通
3. 完成 Phase 3 US1 → 启动成功有画面 / 失败有三维结论 / 取消有独立措辞
4. **STOP and VALIDATE**：在设备上单独验收 US1
5. 通过后再进入 US2、US3

### Incremental Delivery

1. Setup + Foundational → 地基就绪
2. + US1 → 核心链路可用（MVP）
3. + US2 → 「无数据」可归因，回归可定位
4. + US3 → 麦克风链路同样可归因
5. 每个故事独立验收，互不破坏前序行为

### Scope Discipline

本任务列表严格限定在用户已确认的范围「配置修复 + 可观测性」内。**不得**在本轮引入：MVVM 结构迁移、ArkTS 状态管理 V2 迁移、选择器策略重写、Go 运行时侧改动、新增桥接事件类型。

---

## Notes

- 任务按 `plan.md` 的 D1–D7 决策展开，追溯关系见各任务描述内的 `D<编号>` 标注
- `[P]` 表示不同文件且无未完成依赖；**同一文件内的任务一律串行**
- 每个用户故事完成即停下独立验收，验收通过再进入下一故事
- 提交粒度建议：按 Phase 或按用户故事成组提交
- 本会话无可用设备、`devecocli` 在本平台不可用：T032 若无法执行须如实记录为「未执行」，不得伪造通过