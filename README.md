# 色度标定仪 · 算法库换版 Linux 诊断 API

一批色度标定样片在处理过程中更换了同名算法库 `libcal.so`，晚回的读数
需要查清**实际执行的是哪一版库**。本项目交付一个 Linux 诊断 API：

- 每次调用都**重新执行随服务交付的自有 ELF 样例** `cal_sample`（全新进程）；
- 样例在**同一进程内处理全部 4096 条记录**，并按事故时间线真实完成
  两版同名库的换库、`dlclose` 卸载与重新 `dlopen` 装入；
- 调用方选择记录号，API 返回该记录的**标定值**、**实际执行库的 ELF Build ID**
  （由执行函数地址经 `dl_iterate_phdr` 从映射的 `PT_NOTE/NT_GNU_BUILD_ID`
  读取，而不是读文件名或编译期字符串）、**装载实例号**，以及**全批完成数**
  和经 `/proc/self/maps` 核验的**实际装卸事件**；
- 另提供**回调试跑 API**：用随服务交付的 `cal_trial` ELF 真实 `dlopen`
  两版标定库，复现“旧库回调新版”场景，返回各段实测读数、舍入模式与
  实际执行线程号（见下文“回调试跑 API”）。

## 事故复现时间线（每次重跑均一致）

两版库文件名与 SONAME 完全相同，均为 `libcal.so`，但 Build ID 不同：

| 版本 | 编译定义 | 标定值 | Build ID（由 `native/build.sh` 实际产出；因增加了舍入 API，与旧基线不同，以运行结果为准） |
|---|---|---|---|
| 旧库 old | `-DCAL_VARIANT=1 -DCAL_VALUE=101` | 101 | 运行 `readelf -n native/dist/libs/old/libcal.so` 查看 |
| 新库 new | `-DCAL_VARIANT=2 -DCAL_VALUE=102` | 102 | 运行 `readelf -n native/dist/libs/new/libcal.so` 查看 |

样例在每个独立临时工作目录中重建活动路径 `libcal.so`，事件顺序为：

1. **装载实例 1（旧库，inode A，Build ID A）** —— `dlopen` 后用
   `/proc/self/maps` 确认 inode A 确已映射，文件 Build ID 与映射 Build ID
   一致。
2. **1 号记录在旧库开始**：从实例 1 的句柄 `dlsym("calibrate")` 取得函数
   指针并发出 `record_start`。
3. **换库**：把新库文件 `rename()` 原子覆盖活动路径 `libcal.so`
   （inode B）。旧 inode A 的映射因句柄仍打开而继续存在。
4. **1 号记录换库后才完成**：仍调用步骤 2 取得的旧函数指针，从该函数
   地址所在映射读出 Build ID = A，返回 **101** → 记录 1：值 `101`、
   Build ID `A`、**装载实例 1**。
5. **真正卸载实例 1**：`dlclose` 后扫描 `/proc/self/maps`，确认 inode A
   的映射已消失（`verified_unmapped=true`），发出 `unload` 事件。
6. **装载实例 2（新库，inode B，Build ID B）**；**2 号记录先在新库完成**
   → 值 **102**、Build ID `B`、**实例 2**。
7. **真正卸载实例 2** 并经 maps 核实消失。
8. **旧库重装**：此前用硬链接保留的旧 inode A 被 `rename` 回活动路径
   （`same_inode_as_load_instance_1=true`），再次 `dlopen` →
   **装载实例 3**（同一 Build ID A、同一 inode A，但实例号是新的）。
9. **3 号记录用“真正卸载后重新装入的旧库”完成** → 值 **101**、
   Build ID `A`（与 1 号相同）、**实例 3**（与 1 号的实例 1 不同）；
   记录 4–4096 也全部在实例 3 上处理，均为 101/A/3。
10. 发出 `batch_complete`（completed=4096），最后 `dlclose` 实例 3 并
    核实卸载，输出单个 JSON 报告到 stdout。

因此三条关键结论由运行时真实数据给出，并在响应的
`scenario_checks` 中逐条断言：

- 1 号：`calibration_value=101`，`build_id=旧A`，`load_instance=1`；
- 2 号：`calibration_value=102`，`build_id=新B`，`load_instance=2`；
- 3 号：`calibration_value=101`，`build_id=旧A`（与 1 号相同），
  `load_instance=3`（与 1 号不同）；
- 全批 `completed=4096/4096`；3 次 load、3 次 unload 均有 maps 核验。

## 目录结构

```
/workspace
├── Dockerfile                 # 多阶段：gcc 构建 ELF → python:3.11-slim 运行 API
├── compose.yaml               # Docker Compose（主文件，发布 8080/8000）
├── docker-compose.yml         # 与 compose.yaml 相同，兼容 docker-compose v1
├── run.sh                     # 无 Docker 时本地构建并启动 API
├── .dockerignore / .gitignore
├── native/
│   ├── cal.c                  # 算法库源码（同一份，两种编译定义；含舍入/回调包装 API）
│   ├── sample.c               # 自有 ELF 诊断样例（4096 记录 + 时间线 + JSON 输出）
│   ├── trial.c                # 回调试跑 ELF（真实 dlopen 两版库，分 as_is / isolated）
│   ├── build.sh               # 构建 native/dist/{bin,libs/old,libs/new}
│   └── dist/                  # 构建产物（build.sh / Docker 内生成）
├── service/
│   ├── app.py                 # 纯标准库 HTTP API（多端口、路由别名、试跑端点）
│   ├── runner.py              # 定位并每次重新执行 ELF 样例 / 试跑样例、解析 JSON
│   └── requirements.txt      # 无第三方依赖
├── tests/
│   └── verify_e2e.py          # 96 项端到端自检（样例 + 试跑 + HTTP 全路由）
└── README.md
```

## 启动方式

### 方式一：Docker Compose（推荐）

```bash
docker compose up --build -d
# 或旧版 Compose：
docker-compose up --build -d

docker compose ps
docker compose logs -f cal-diagnostic-api
```

镜像内构建并交付的样例布局为：

```
/opt/cal-diagnostic/bin/cal_sample
/opt/cal-diagnostic/bin/cal_trial
/opt/cal-diagnostic/libs/old/libcal.so   # 旧版，标定 101
/opt/cal-diagnostic/libs/new/libcal.so    # 新版，标定 102
```

容器同时在 **8080**（主）和 **8000** 监听，宿主机两个端口均已发布；
内置 `HEALTHCHECK` 访问 `http://127.0.0.1:8080/health`。

```bash
curl http://localhost:8080/health
curl "http://localhost:8080/api/diagnose?record=1"
curl "http://localhost:8000/api/diagnose/2"     # 8000 同样可用
```

停止：`docker compose down`。

### 方式二：本机直接运行（需要 gcc、Python 3.9+、Linux）

```bash
./run.sh                         # 首次自动构建 ELF，监听 0.0.0.0:8080
PORT=9090 ./run.sh               # 自定义端口
LISTEN_PORTS=8080,8000 ./run.sh  # 同时监听多个端口
```

也可以只构建/运行 ELF 样例本身：

```bash
bash native/build.sh
./native/dist/bin/cal_sample > report.json     # 退出码 0 表示全部断言/核验通过
./native/dist/bin/cal_trial --mode as_is > trial.json
./native/dist/bin/cal_trial --mode isolated --callback-rounding half_even
python3 -m json.tool report.json | less
```

## API 说明

服务仅使用 Python 标准库，默认端口 `8080`（可用 `HOST` / `PORT` /
`LISTEN_PORTS` 环境变量调整）。

### `GET /health`

健康检查，返回样例路径、库根目录与批次总数。

### `GET /api/diagnose?record=<1..4096>`（主接口）

也兼容以下等价形式：

- `GET /api/diagnose/<n>`、`GET /diagnose/<n>`、`GET /api/v1/diagnose/<n>`
- `GET /diagnose?record=<n>`、`GET /api/report?record=<n>`
- `POST /api/diagnose`，JSON 体 `{"record": 1}`
  （也接受 `record_no` / `record_number` / `n` / `id`）

响应关键字段（同时提供驼峰/别名，便于调用方对接）：

```json
{
  "ok": true,
  "run_id": "calrun-...",
  "record": 1,
  "calibration_value": 101,
  "build_id": "559567660b3e0d9c1fbf3b113a5f74c8f57738f1",
  "load_instance": 1,
  "library": "libcal.so",
  "variant": "old",
  "total_records": 4096,
  "completed": 4096,
  "failed": 0,
  "batch": { "total_records": 4096, "completed": 4096, "failed": 0,
             "all_completed": true, "processed_in_single_process": true },
  "events": [ /* 全部 19 个时间线事件 */ ],
  "load_unload_events": [ /* load/unload/swap/restore 实际装卸事件 */ ],
  "anchors": { "1": {...}, "2": {...}, "3": {...} },
  "scenario_checks": { "record_1_and_3_same_build_id": true, ... },
  "scenario_all_checks_passed": true
}
```

- `build_id` 是**实际执行所选记录的函数所在映射**的 Build ID：样例对
  `dlsym` 得到的函数地址调用 `dl_iterate_phdr`，判断地址落在哪个
  `PT_LOAD` 区间，再解析该映射的 `PT_NOTE` 中的 `NT_GNU_BUILD_ID`。
  因此 1 号记录即使在换库后才执行，报告的仍是旧映射 A。
- `load_instance` 是进程内**每次真正新装入**的单调实例号
  （1=旧首装，2=新库，3=旧库卸载后重装）。每次 API 请求都是全新样例
  进程，实例号在该次重跑内从 1 开始。
- `events` / `load_unload_events` 中每个 load/unload 都带有
  `maps_mapping_present` / `verified_unmapped` 与 inode、设备号、
  文件 Build ID、映射 Build ID、`build_id_consistent` 等核验字段；
  swap/restore 事件记录换库前后的 inode 与 Build ID。
- 响应头 `X-Run-Id` 与体中 `run_id` 一致；连续两次调用 `run_id` 与
  样例进程 PID 均不同，可证明“每次重跑”。

错误约定：记录号缺失/非整数/超出 `1..4096` 返回 `400`；未知路径 `404`；
ELF 样例执行失败或输出非法 JSON 返回 `502` 并附样例 stderr 尾部。

### `GET /api/run`

重跑样例并返回**完整原始报告**（含全部 4096 条记录
`records[{n,value,build_id,instance}]` 与全部事件），用于离线核对。

### `GET /api/trial?mode=as_is` 与 `GET /api/trial?mode=isolated`（回调试跑）

也接受以下等价形式：

- `GET /api/trial/<as_is|isolated>`、`GET /trial?mode=...`、
  `GET /api/callback-trial?mode=...`、`GET /api/v1/trial?mode=...`
- `POST /api/trial`，JSON 体 `{"mode": "isolated",
  "callback_rounding": "half_even"}`
  （模式别名 `isolation` / `context` / `run_mode`；舍入别名
  `callbackRounding` / `rounding` / `round`）

每次请求都会在**全新进程**中重新执行试跑 ELF `cal_trial`：它真实
`dlopen` 两版同名 `libcal.so`，旧库先把自己的舍入改成**向下**，再回调
新版。工位契约是 `101.5` **向上舍入 → 102**。

| 模式 | 回调舍入 | 回调读数 | 旧库收尾 | 下一片 | 实测结论 |
|---|---|---|---|---|---|
| `as_is`（共享上下文） | 被旧库改成 `down` | **101** | 101 | **102** | 回调被旧库上下文带偏，白板读到 101 |
| `isolated`（独立线程/上下文） | `half_up` | **102** | 101 | **102** | 回调读数正确，旧库收尾与下一片不受影响 |
| `isolated` | `half_even` | 报错（无读数） | 101 | **102** | 就近舍入（中点取偶）不受支持，原错误原样保留 |

响应关键字段：

```json
{
  "ok": true,
  "kind": "callback_rounding_trial",
  "run_id": "caltrial-...",
  "mode": "isolated",
  "isolated": true,
  "callback_rounding": "half_up",
  "readings": {"callback": 102, "old_wrap_up": 101, "next_slice": 102},
  "rounding_modes": {"callback": "half_up", "old_wrap_up": "down",
                     "next_slice": "half_up"},
  "thread_ids": {"process_pid": ..., "main": ..., "callback": ...},
  "threads": {"callback_on_main_thread": false,
              "callback_on_separate_thread": true, ...},
  "segments": [
    {"segment": "callback", "executed_library": "new", "variant": 2,
     "build_id": "...", "rounding_mode": "half_up", "raw": 101.5,
     "reading": 102, "error": null, "thread_id": 123, "thread_role": "isolated_callback"},
    {"segment": "old_wrap_up", "executed_library": "old", ... "reading": 101},
    {"segment": "next_slice", "executed_library": "old", ... "reading": 102}
  ],
  "callback_error": null,
  "callback_error_preserved": null,
  "all_checks_passed": true
}
```

- 每个 `segment` 都带**实测读数** `reading`（出错时为 `null`）、
  **实际生效的舍入模式** `rounding_mode`、实际执行库及该映射的
  `build_id`（由函数地址经 `dl_iterate_phdr` 读取）、以及**实际执行
  线程号** `thread_id`（Linux `gettid`）。`as_is` 时回调与主线程相同；
  `isolated` 时回调运行在独立工作线程，`thread_id` 与主线程不同。
- `callback_error_preserved`：仅当回调报错时有意义。`half_even` 请求的
  原始错误码与错误文本经旧库收尾后**未被改写**，原样出现在
  `callback_error` 中，故为 `true`。
- `old_wrap_up` 段是旧库在回调结束后、仍按 `down` 完成的自身计算；
  随后旧库恢复工位设置，`next_slice` 段按 `half_up` 得到 102。三者
  在隔离试跑（含回调报错）时仍分别为 101 和 102。
- 参数非法（未知 `mode`、未知舍入、或在 `as_is` 下请求 `half_even`）
  返回 `400`；试跑 ELF 不存在或无法执行返回 `502`。试跑自身场景断言
  失败时仍返回 `200`，但体中 `ok` / `all_checks_passed` 为 `false`，
  以便调用方看到实测数据。

### `GET /`

中文使用说明页（含三记录判定表与 curl 示例）。

## 自检

```bash
python3 -I tests/verify_e2e.py            # 默认在 127.0.0.1:18080 起服务
python3 -I tests/verify_e2e.py 19090      # 指定端口
```

该脚本共 96 项检查：直接运行样例核对 1/2/3/4096 号记录与装卸事件；
直接运行试跑 ELF 核对 as_is / isolated / half_even 三组的读数、舍入模式
与线程号；启动 API 后经 HTTP 验证诊断与试跑端点、路由别名、POST、边界与
错误码、`/api/run`、说明页，以及“连续两次调用产生不同 run_id / 进程 PID”。

手工核对 Build ID：

```bash
readelf -n native/dist/libs/old/libcal.so | grep 'Build ID'
readelf -n native/dist/libs/new/libcal.so | grep 'Build ID'
# 两版 SONAME 同名：
readelf -d native/dist/libs/old/libcal.so | grep SONAME
readelf -d native/dist/libs/new/libcal.so | grep SONAME
```

## 实现要点与边界

- 两版库由 `native/cal.c` 以不同宏编译，输出文件名与 `-Wl,-soname,libcal.so`
  完全相同；`-Wl,--build-id=sha1` 使内容不同的两版拥有不同 Build ID。
- 换库采用“活动路径 + 原子 `rename` 覆盖”，与现场“同名库被替换”一致；
  旧映射在句柄关闭前继续服务 1 号记录，这正是“旧库开始、换库后完成”
  且执行代码仍属旧版的机制。
- 为保证新库/旧库重装都被加载器当作**全新映射**，每次 `dlopen` 前都先
  `dlclose` 并以 `/proc/self/maps` 确认旧映射消失；旧库原始 inode 通过
  同目录硬链接保留，重装时 rename 回活动路径，可证明 3 号与 1 号是
  “同一 Build ID、同一 inode、不同装载实例号”。
- API 为多线程标准库服务，每个请求一个样例子进程；单次样例约 70 ms、
  JSON 约 370 KB，无缓存、无第三方依赖。
- 试跑 ELF `cal_trial` 与 `cal_sample` 共用同一套 ELF Build ID 读取逻辑；
  它用 `RTLD_LOCAL` 同时 `dlopen` 两版同名库（实测两版可共存、各返回
  1/2 版本号），再通过导出的 `cal_round` / `cal_delegate` 完成
  “旧库改向下 → 回调新版 → 旧库收尾 → 恢复工位设置”的真实调用链。
  `isolated` 的独立性由“独立 `cal_round_ctx` + 独立工作线程”共同保证，
  因此回调的 `thread_id` 与主线程不同，而读数按回调自己的 `half_up`
  得到 102；`half_even` 的错误由新版库真实产生（返回码 -2），旧库仅在
  收尾后恢复舍入，不改写回调的错误码与文本。
- 运行环境：Linux x86_64（样例按 ELF64 解析 note）；容器基础镜像
  `gcc:12-bookworm` 构建、`python:3.11-slim-bookworm` 运行。
