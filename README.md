# 色度标定仪 · 算法库换版 Linux 诊断 API

一批色度标定样片在处理过程中更换了同名算法库 `libcal.so`，晚回的读数
需要查清**实际执行的是哪一版库**。本项目交付一个 Linux 诊断 API：

- 每次调用都**重新执行随服务交付的自有 ELF 样例** `cal_sample`（全新进程）；
- 样例在**同一进程内处理全部 4096 条记录**，并按事故时间线真实完成
  两版同名库的换库、`dlclose` 卸载与重新 `dlopen` 装入；
- 调用方选择记录号，API 返回该记录的**标定值**、**实际执行库的 ELF Build ID**
  （由执行函数地址经 `dl_iterate_phdr` 从映射的 `PT_NOTE/NT_GNU_BUILD_ID`
  读取，而不是读文件名或编译期字符串）、**装载实例号**，以及**全批完成数**
  和经 `/proc/self/maps` 核验的**实际装卸事件**。

## 事故复现时间线（每次重跑均一致）

两版库文件名与 SONAME 完全相同，均为 `libcal.so`，但 Build ID 不同：

| 版本 | 编译定义 | 标定值 | Build ID（本机 gcc-12/binutils 2.40 构建，跨路径可复现；镜像内以实际产物为准） |
|---|---|---|---|
| 旧库 old | `-DCAL_VARIANT=1 -DCAL_VALUE=101` | 101 | `559567660b3e0d9c1fbf3b113a5f74c8f57738f1` |
| 新库 new | `-DCAL_VARIANT=2 -DCAL_VALUE=102` | 102 | `a4634be47741cd3f793cec1f73b7c448b7c58a27` |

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
│   ├── cal.c                  # 算法库源码（同一份，两种编译定义）
│   ├── sample.c               # 自有 ELF 诊断样例（4096 记录 + 时间线 + JSON 输出）
│   ├── build.sh               # 构建 native/dist/{bin,libs/old,libs/new}
│   └── dist/                  # 构建产物（build.sh / Docker 内生成）
├── service/
│   ├── app.py                 # 纯标准库 HTTP API（多端口、路由别名）
│   ├── runner.py              # 定位并每次重新执行 ELF 样例、解析 JSON
│   └── requirements.txt      # 无第三方依赖
├── tests/
│   └── verify_e2e.py          # 53 项端到端自检（样例断言 + HTTP 全路由）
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

### `GET /`

中文使用说明页（含三记录判定表与 curl 示例）。

## 自检

```bash
python3 -I tests/verify_e2e.py            # 默认在 127.0.0.1:18080 起服务
python3 -I tests/verify_e2e.py 19090      # 指定端口
```

该脚本共 53 项检查：直接运行样例核对 1/2/3/4096 号记录与装卸事件；
启动 API 后经 HTTP 验证三个锚点、全部路由别名、POST、边界与错误码、
`/api/run`、说明页，以及“连续两次调用产生不同 run_id / 进程 PID”。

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
- 运行环境：Linux x86_64（样例按 ELF64 解析 note）；容器基础镜像
  `gcc:12-bookworm` 构建、`python:3.11-slim-bookworm` 运行。
