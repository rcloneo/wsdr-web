# wifi-sdr 完整部署方案：GitHub Actions 云端编译 → 自建 Web 管理服务 → 跨设备远程管理

> 适用环境：Debian 13 (trixie) x86_64 / 2 GB 内存 / RTL8812BU（0bda:b812）/ USB 3.0 直连 / 无头监听
> 方案定位：整合前序「方案 B」——基于上游 `wsdrcore` 自建带认证的 HTTP/WebSocket 管理服务，实现在任意内网设备浏览器中**完整管理**（调谐、速率、增益、扫频、启停、频谱与瀑布），而非仅只读查看。
> 验证状态：所有命令、API 与源码调用均依据上游 `snokvist/wsdr-studio`、`snokvist/wifi-sdr`（现重定向至 `snokvist/waybeam-sdr`）、`snokvist/devourer` 的当前源码核对；**未在 2 GB 实机完成端到端编译与运行**，部署后请按第 9 节验收。

---

## 1. 架构与数据流

```text
┌─────────────────────────────────────────────────────────────────────────┐
│ GitHub Actions (ubuntu-24.04, glibc 2.39)                               │
│   cook snokvist/wsdr-studio + pinned wifi-sdr + devourer                │
│   add_subdirectory(webd) → 编译 wsdr-webd (链接 wsdrcore)                │
│   Artifact: wsdr-webd / index.html / LICENSE / .service                 │
└───────────────────────────────┬─────────────────────────────────────────┘
                                │ 下载 tar.gz，宿主机零编译工具链
                                ▼
┌─────────────────────────────────────────────────────────────────────────┐
│ Debian 13 宿主机 (2 GB RAM, root, MemoryMax=768M)                        │
│   USB 3.0 ── RTL8812BU ── wsdrcore::Receiver                            │
│                              │ BankSink（仅 memcpy 到 4 MiB 预分配池）    │
│                              ▼                                          │
│                         DSP 线程（256 点 FFT, ~4 Hz）                    │
│                              │ 仅频谱行，无 IQ 落盘                      │
│                              ▼                                          │
│                     wsdr-webd :8080 (Bearer + one-shot ticket)          │
└───────────────────────────────┬─────────────────────────────────────────┘
                                │ 127.0.0.1:8080（Caddy 反代 TLS :443）
                                ▼
                    手机 / PC / 平板浏览器（完整 Web 管理）
```

**关键取舍**：不复用 `wsdr-studiod` 的 HTTP 层。上游 `Server::listen()` 硬编码 `127.0.0.1`、`host_ok()` 仅接受本机 Host、`/ws` token 仅经 Electron IPC 传递，README 明确 "No remote access"。自建服务把鉴权边界放在 **Bearer token + 一次性 WebSocket ticket**，因此可以安全监听内网地址，同时保留上游的 DSP/射频 bring-up 能力（`wsdrcore`）。

| 路径 | 远程能力 | 系统侵入 | 适用 |
|---|---|---|---|
| A. SSH 隧道 + `wsdr-studiod` Overview | 只读频谱/瀑布 | 无 | 临时查看 |
| **B. 自建 `wsdr-webd`（本文）** | **完整调谐/启停/扫频/频谱** | **一个 systemd 单元 + 一个 token 文件** | **正式远程管理** |
| C. 反向代理绕过 `wsdr-studiod` 校验 | 完整 | 低，但破坏上游安全模型 | 不推荐 |

---

## 2. 上游依据与版本基线

| 项目 | 事实 |
|---|---|
| 采集核心 | `snokvist/wifi-sdr` 已重定向至 `snokvist/waybeam-sdr`；`wsdr-studio` 的 `.gitmodules` 仍指向 `https://github.com/snokvist/wifi-sdr.git`，子模块锁定了 `external/devourer` |
| 关键 API | `wsdr::Receiver::open/start/set/stop/close/sweep/status/caps`；`BankSink = std::function<void(const uint8_t*, size_t, const BankMeta&)>`；`wsdr::request_usb3()`；`wsdr::la_i/la_q`；`Stream8822b::kBankSamples = 8192` |
| 频谱参考 | `web/wsdr_web.cpp` 的 `wsdr_cmd()` 与 256 点 radix-2 FFT 事件 `{"ev":"spectrum","f0":..,"df":..,"db":[...]}` |
| 流线程约束 | `receiver.h` 明确要求 BankSink 运行在 libusb 事件线程上**只做拷贝**，任何耗时操作都会触发芯片侧 deadline fault；本实现据此采用预分配 64×64 KiB 池 |
| 编译基线 | Debian 13 提供 GCC 14.2 / CMake 3.31 / Python 3.13；云端 `ubuntu-24.04` 的 glibc 2.39 二进制可运行于 Debian 13 的 glibc 2.41 |
| 许可 | `wifi-sdr`、`devourer` 与自建 `wsdr-webd` 均为 GPL-2.0-only，产物分发须附许可证与源码获取方式 |

---

## 3. 配套工程文件清单

本方案在工作区提供以下可直接使用的文件：

| 文件 | 用途 | 部署位置 |
|---|---|---|
| `webd/wsdr-webd.cpp` | 自建 Web 管理服务完整源码（认证、USB 3、频谱、命令协议） | 构建机/GitHub 仓库 `webd/wsdr-webd.cpp` |
| `webd/CMakeLists.txt` | CMake 集成片段，链接 `wsdrcore` | `webd/CMakeLists.txt` |
| `web/index.html` | 单文件管理台（登录、频谱、瀑布、调谐、扫频） | `web/index.html` → 宿主机 `/opt/wsdr-webd/web/` |
| `wsdr-web-build.yml` | GitHub Actions 云端编译与打包工作流 | `.github/workflows/wsdr-web-build.yml` |
| `wsdr-webd.service` | systemd 单元模板 | `/etc/systemd/system/wsdr-webd.service` |

---

## 4. 第一步：GitHub Actions 云端编译

### 4.1 准备自己的 GitHub 仓库

新建仓库（建议私有），放入：

```text
.github/workflows/wsdr-web-build.yml
webd/CMakeLists.txt
webd/wsdr-webd.cpp
web/index.html
wsdr-webd.service
```

工作流锁定 `ubuntu-24.04`（不使用 `ubuntu-latest`，其已切换至 26.04，glibc 可能高于 Debian 13）。核心步骤：

1. 检出 `snokvist/wsdr-studio` 并初始化 pinned 子模块（`external/wifi-sdr` → `external/devourer`，**不用 `--recursive`**，避免拉取reference trees）；
2. 将子模块 URL 显式重写为 `https://github.com/snokvist/waybeam-sdr.git` 以适配仓库改名；
3. 安装 `cmake g++ pkg-config libusb-1.0-0-dev libfftw3-dev libboost-dev nlohmann-json3-dev binutils-mipsel-linux-gnu xxd`；
4. 把 `webd/` 注入 `wsdr-studio` 并追加 `add_subdirectory(webd)`；
5. `cmake --build ... --target wsdr-webd`，打包二进制、前端、`LICENSE` 与 `.service` 为 `wsdr-webd-ubuntu24.04-x86_64.tar.gz`。注意 `wsdr-studio` 所固定的 `wifi-sdr` 子模块提交不含 `LICENSE` 文件，工作流会回退下载 `waybeam-sdr/main/LICENSE`（GPL-2.0 正文），并在 `NOTICE.txt` 中记录三者的精确 pinned commit SHA 与源码获取地址，以满足 GPL-2.0 合规要求。

### 4.2 触发与下载

在仓库 Actions 页手动触发 `workflow_dispatch`，或推送至 `main` 分支自动触发。下载 Artifact 并核对 glibc 与动态库：

```bash
# 本地检查产物
tar -tzf wsdr-webd-ubuntu24.04-x86_64.tar.gz
# 预期包含：bin/wsdr-webd, web/index.html, wsdr-webd.service, license/*
```

若需长期保存二进制，可在工作流末尾追加 `softprops/action-gh-release` 步骤上传为 Release 资产（注意 GPL 合规须同时提供源码获取方式）。

---

## 5. 第二步：宿主机准备（Debian 13 / 2 GB）

### 5.1 运行时依赖（仅一个包）

```bash
sudo apt-get update
sudo apt-get install -y libusb-1.0-0 curl
```

宿主机**不需要**安装编译器、Boost、FFTW、nlohmann-json、CMake 或任何 GUI 包。

### 5.2 屏蔽内核 `rtw88_8822bu`（USB 3 模式必需）

RTL8812BU 冷插后先以 USB 2 枚举，内核 `rtw88_8822bu` 会抢占设备。最小可逆转义配置：

```bash
echo 'blacklist rtw88_8822bu' | sudo tee /etc/modprobe.d/zz-wsdr-webd.conf
sudo modprobe -r rtw88_8822bu
# 重新插拔网卡（不可省略）
lsusb | grep 0bda:b812
```

恢复普通 Wi-Fi 功能：`sudo rm /etc/modprobe.d/zz-wsdr-webd.conf && sudo modprobe rtw88_8822bu`。
若宿主还需要这块卡做普通 Wi-Fi，请另配一张网卡；被接管为 SDR 后它不再是 `wlan*` 接口。

> `wsdr-webd` 启动时先通过 libusb 扫描匹配 `pid` 的网卡并解析具体 `(bus, port)`（等待设备枚举最多约 3 秒），再调用 `wsdr::request_usb3()` 完成 USB 2 → USB 3 切换并等待 SuperSpeed 重新枚举最多 8 秒（重枚举后 `bus`/`port` 可能变化，服务会自动更新），与 `wsdr-studiod` 的 `Engine::open_adapter()` 机制一致，无需手工执行 `wsdr_usbmode`。
> 以 root 运行服务时可省略 `tools/70-wsdr.rules`；若改为非 root 运行，需安装该 udev 规则并 `sudo udevadm control --reload`。

### 5.3 2 GB 内存相关

Debian 13 起 `/tmp` 默认为 tmpfs、上限为物理内存 50%（1 GB）。本方案**不写 IQ 文件、不使用 `/dev/shm`**，因此无需修改 `/tmp` 限额；`wsdr-webd.service` 已设 `PrivateTmp=true` 与 `MemoryMax=768M`。

---

## 6. 第三步：投递二进制与启动服务

```bash
sudo mkdir -p /opt/wsdr-webd/bin /opt/wsdr-webd/web /etc/wsdr-webd
sudo tar -xzf wsdr-webd-ubuntu24.04-x86_64.tar.gz -C /tmp/wsdr-dist
sudo install -m 0755 /tmp/wsdr-dist/bin/wsdr-webd /opt/wsdr-webd/bin/
sudo install -m 0644 /tmp/wsdr-dist/web/index.html /opt/wsdr-webd/web/
sudo install -m 0644 /tmp/wsdr-dist/wsdr-webd.service /etc/systemd/system/

# 生成访问令牌（至少 32 位十六进制字符），仅 root 可读
openssl rand -hex 32 | sudo tee /etc/wsdr-webd/token >/dev/null
sudo chmod 0600 /etc/wsdr-webd/token

sudo systemctl daemon-reload
sudo systemctl enable --now wsdr-webd
journalctl -u wsdr-webd -f
```

启动日志应出现 `listening on 0.0.0.0:8080 ... upstream log off` 与 `auto open: {"type":"ack",...,"superspeed":true,...}`。上游 `wsdrcore` 的逐 bank 诊断日志默认静默（见第 10.2 节），排障时可临时加 `--upstream-log` 恢复。

**关键参数**（均在 `wsdr-webd.service` 的 `ExecStart` 中）：

| 参数 | 默认值 | 说明 |
|---|---|---|
| `--bind` / `--port` | `0.0.0.0:8080` | 建议仅监听内网地址，例如 `--bind 192.168.1.10` |
| `--token-file` | — | 也可通过环境变量 `WSDR_WEB_TOKEN` 传入；**不要使用 `--token` 明文写在命令行**（`ps` 可见） |
| `--pid` | `0xb812` | OEM 卡仍用 `0xb812`（别名表在 `wsdrcore` 内处理） |
| `--freq` / `--rate` | `5800e6` / `1`（40 MS/s 连续） | `fs = 80 MHz >> rate_sel`；`0`=80 MS/s gapped、`1`=40 MS/s、`2`=20 MS/s、`3`=10 MS/s、`4`=5 MS/s、`5`=2.5 MS/s |
| `--depth` | `512` | 排队中的 bulk-IN URB 数（每个约 16 KiB）；512 = 8 MiB，处于内核默认 16 MiB `usbfs_memory_mb` 预算内；40 MS/s 下上游实测默认 256 丢 2.0–2.7%，512 降至 0.003–0.14%；0 表示交由上游自动选择，最大 1024 |
| `--no-usb3` | 关闭 | 仅当确认不需要 USB 3 时使用 |
| `--upstream-log` | 关闭 | 恢复上游 `stream:` / `devourer [I]` 逐 bank 诊断输出，仅用于排障；默认静默以防 journald 刷屏 |
| `--allow-host` / `--allow-origin` | 空（宽松） | 启用后限制 Host 与浏览器 Origin，用于防御 DNS rebinding / 跨站 WS |

---

## 7. 第四步：跨设备 Web 访问与 TLS

### 7.1 推荐：Caddy 反向代理 + 内网 HTTPS

```bash
sudo apt-get install -y caddy
# /etc/caddy/Caddyfile
# sdr.internal {
#     reverse_proxy 127.0.0.1:8080
# }
```

Caddy 会自动为内网域名签发私有 CA 证书（客户端需信任该 CA，或使用 `tls internal` 后分发根证书）。优势：

- 浏览器在 HTTPS 下自动允许 WebSocket 升级，且避免 HTTP 内网页面被混合内容策略拦截；
- 服务进程仍只监听 `127.0.0.1:8080`（把 `wsdr-webd.service` 的 `--bind` 改为 `127.0.0.1`），只暴露 443 端口；
- Caddy 默认保留 `Host` 头，因此 `origin_ok()` 看到的 `Origin: https://sdr.internal` 与 `Host: sdr.internal` 同源，校验通过。

若反代后 Host/Origin 不一致（例如上游另加了一层代理），在 `ExecStart` 追加 `--allow-origin https://sdr.internal`；若启用了 `--allow-host`，则填 `--allow-host sdr.internal`。

防火墙仅放行必要端口：

```bash
sudo ufw allow from 192.168.1.0/24 to any port 443 proto tcp
# 若不用反代而直连 8080：sudo ufw allow from 192.168.1.0/24 to any port 8080 proto tcp
```

管理设备打开 `https://sdr.internal`，输入 token 即可使用完整管理台（浏览器把 token 仅存于 `sessionStorage`）。

### 7.2 隔离内网直连（最简）

不做反代，直接 `http://<宿主机IP>:8080`，此时浏览器为非安全上下文但局域网 HTTP 仍允许 WebSocket。仅限可信隔离内网；不要把 8080 暴露到公网。

---

## 8. Web 管理台与命令协议

### 8.1 鉴权流程

1. 浏览器 `POST /api/ticket`，带 `Authorization: Bearer <token>`，取得 **60 秒有效、一次性**的 ticket；
2. 浏览器建立 `ws(s)://<host>/ws?ticket=<ticket>`；服务端校验后立即作废该 ticket；
3. 所有 `/api/*`（除 `/api/health`）均要求 Bearer token；token **不出现在 URL 中**，避免浏览器历史与代理日志泄露；
4. 同时校验 `Host` 白名单（如配置）与 `Origin` 同源/白名单，阻断 DNS rebinding 与跨站 WebSocket 劫持。

### 8.2 HTTP API

| 方法 | 路径 | 鉴权 | 说明 |
|---|---|---|---|
| GET | `/api/health` | 否 | `{"app":"wsdr-webd","protocol":1}`，仅存活探针 |
| POST | `/api/ticket` | Bearer | 换取一次性 WS ticket |
| POST | `/api/cmd` | Bearer | 提交控制命令 JSON，异步返回 `ack`/`error` |

### 8.3 WebSocket 命令与事件

下行事件：`status`（芯片/状态/计数/当前频率速率增益）、`spectrum`（`f0`、`df`、`db[256]`，约 4 Hz）、`notice`、`ack`、`error`。

上行命令示例：

```json
{"cmd":"open",   "pid":45874, "freq":5800000000, "rate_sel":1, "gain_db":20, "usb3":true}
{"cmd":"set",    "freq":5760000000, "rate_sel":2, "gain_db":25}
{"cmd":"sweep",  "centres":[5650e6,5690e6,5730e6,5770e6], "dwell_ms":280, "gap_ms":0}
{"cmd":"sweep",  "centres":[], "dwell_ms":280, "gap_ms":0}
{"cmd":"close"}
{"cmd":"status"}
```

`rate_sel` 映射为 `fs = 80 MHz >> rate_sel`：`0=80 MS/s（仅 gapped）`、`1=40`、`2=20`、`3=10`、`4=5`、`5=2.5 MS/s`。USB 3 下 `1` 为最高连续档；需要 80 MHz 宽谱时须同时设 `"allow_gapped":true`。

管理台页面提供频率/档位/增益输入、Open/Set/Close、扫频起止步进与驻留时间设置，并绘制频谱与滚动瀑布，适合放在大屏或手机上做日常监测。

---

## 9. 资源预算与性能边界

| 维度 | 数值 / 约束 |
|---|---|
| 宿主机内存 | 常驻约 30–60 MiB（8 MiB / 128 槽 bank 池 + Beast/FFT）；`MemoryMax=768M` 留足 2 GB 宿主余量 |
| 流线程开销 | 只做 `memcpy` 通知，无分配、无 FFT；符合 `receiver.h` 的 deadline 要求 |
| 频谱推送 | 256 bin JSON 约 1.8 KB/行 × 4 Hz ≈ 7.2 KB/s/客户端；最多 8 个并发 WS 客户端，慢客户端丢弃最旧频谱行 |
| USB 3 链路 | `--rate 1`（40 MS/s 连续）约 160–320 MB/s（取决于单/双路径 C2H）；`--rate 2`（20 MS/s）约 80–160 MB/s；`--rate 3`（10 MS/s，弱 xHCI 稳定默认）约 40–80 MB/s |
| 磁盘 I/O | **零 IQ 落盘**；仅 systemd journald 少量启动/错误日志 |
| CPU | FFT 每 250 ms 处理约 4 个 bank 的 256 点抽样，负载可忽略；主要开销在 libusb 与内核 xHCI |
| 频段与能力 | 仅接收 2.4/5 GHz；不解码 DJI/Walksnail 加密数字图传；本服务无发射与录制实现 |

---

## 10. 验收清单与故障排查

### 10.1 验收清单

```bash
TOKEN=$(sudo cat /etc/wsdr-webd/token)

# 1. 存活探针（无需 token）
curl -s http://127.0.0.1:8080/api/health

# 2. 设备状态：确认 state=Streaming、superspeed=true、fs=40000000.0、depth=512、drops/restarts/stale 为 0 或稳定
curl -s -H "Authorization: Bearer $TOKEN" -X POST http://127.0.0.1:8080/api/cmd \
  -d '{"cmd":"status"}'

# 3. 鉴权负向测试：无 token 必须返回 403
curl -s -o /dev/null -w '%{http_code}\n' -X POST http://127.0.0.1:8080/api/ticket

# 4. 远程浏览器访问 https://sdr.internal，输入 token 后频谱与瀑布持续刷新

# 5. 零落盘验证：运行 10 分钟后确认无大文件产生
find /opt/wsdr-webd /var/lib/wsdr-webd -type f -size +1M 2>/dev/null
```

持续运行 30 分钟后再次查看 `status`：若 `banks` 持续增长、`restarts`/`drops`/`stale`/`rxdma_stalls` 无明显上升，即链路稳定。

### 10.2 常见故障

| 现象 | 根因 | 处置 |
|---|---|---|
| `auto open` 报 `{"kind":"usb3","msg":"adapter not found"}` | 旧版 `wsdr-webd` 未解析 `bus`/`port` 即调用 `request_usb3()`，或启动时网卡尚未枚举 | 升级至 commit `6f2fe21` 及之后的产物；确认 `lsusb` 可见 `0bda:b812`，网卡就位后也可在 Web 页点「打开 / 重新打开适配器」 |
| `open` 报 `permission` | `rtw88_8822bu` 仍占用设备，或权限不足 | 检查黑名单是否生效并重插网卡；非 root 运行时安装 `tools/70-wsdr.rules` |
| `superspeed=false` | 端口/线缆无 USB 3 线路，或 xHCI 端口质量差 | 换主板后置 USB 3 口、换短线；同机不同端口实测差异显著 |
| `status=11/SEGV` 反复重启、Web 频繁断开 | 旧版 `on_bank()` 在槽位池与 `_ready` 同时为空时对空 deque 调用 `front()`；40 MS/s 下 DSP 每 250 ms 才归还槽位，约 13 ms 即耗尽 64 槽 | 升级至包含槽位池修复的构建（128 槽 + DSP 即时回收 + 空池直接丢 bank）；并按下列速率阶梯降速 |
| `journalctl` 被 `stream: bank ... dropped` / `stray bank ...` 刷屏 | 上游 `stream88xx.cpp` 在链路丢 bank 时直接 `fprintf(stderr, ...)`，不受 `Logger::set_level()` 控制；每条坏 bank 都输出 | 升级至带 `--upstream-log` 开关的构建：默认将 fd 2 导向 `/dev/null`、自身日志保留在 `g_diag`，并设 `LogRateLimitIntervalSec=10s` / `LogRateLimitBurst=30`；排障时加 `--upstream-log` 临时恢复 |
| `stream: ... skipped by the chip` / `stray bank ... part 3` / `framing: the trailer after 3 of 4 data parts` | USB 3 链路或主机 xHCI 端口投送不及时（芯片 RX-DMA 来不及启动 bank、bulk 包边界错位）；若 20 MS/s 仍每秒数百次丢弃，属端口/线缆/主机实时性瓶颈 | 按 `--rate 1`（40 MS/s）→ `--rate 2`（20 MS/s）→ `--rate 3`（10 MS/s）→ `--rate 4`（5 MS/s）逐级降速验证；换主板后置 USB 3 口与短屏蔽线，不经过 Hub/前置面板/转接头；核对线程级 `ps -eLo pid,tid,cls,rtprio,comm | grep wsdr-webd` 是否有 `FF/10` 的流线程、`cat /sys/module/usbcore/parameters/usbfs_memory_mb` 是否 ≥ 64、`lsusb -t` 是否为 `5000M` |
| `state=Error` / `restarts` 递增 | RX-DMA stall 或 USB 传输丢 bank | 换 xHCI 端口；按上条降速，并用 `curl .../api/cmd -d '{"cmd":"status"}'` 观察 `drops`/`stale`/`rxdma_stalls` 是否停止增长 |
| `state=lost` / `gave_up=adapter_lost` / `error=adapter lost: bulk-IN status 1` | 热插拔或换 USB 口时 `bulk-IN` 传输出错（`LIBUSB_TRANSFER_ERROR = 1`），随后芯片寄存器不可读，上游 `Receiver::worker()` 判定 `AdapterLost` 并终止 worker（不再自动恢复，线程表中 `FF/10` 流线程消失属预期） | 设备重新插稳后执行 `{"cmd":"open"}`（`do_open` 会重建 `Receiver`）或 `sudo systemctl restart wsdr-webd`；`dmesg -T \| tail -40` 核对是否发生电气断开/链路复位；换口操作应在停流或 `--rate 2` 下进行 |
| WS 连接 403 | ticket 过期（60 s）或已被消费 | 刷新页面重新登录取票；勿手工复用 ticket |
| 反代后 Host/Origin 403 | Caddy/nginx 改写了 Host 或跨域名访问 | 追加 `--allow-host` / `--allow-origin`，或保持 Host 原值转发 |
| 2.4 GHz 邻近链路丢包 | USB 3.0 高速传输辐射抬升 2.4 GHz 底噪（实测可达约 20 dB） | 优先监测 5.8 GHz；屏蔽短线、远离 2.4 GHz 天线 ≥0.5 m；必要时改用 USB 2 + 5 MS/s |
| 页面无频谱但 `banks` 增长 | 浏览器未连上 WS 或选了 gapped 档位 | 检查 ticket 与连接状态；gapped 档位需 `allow_gapped` |

### 10.3 日志降噪与 USB 链路诊断

上游 `wsdrcore` 的流诊断直接写 `stderr`（`stream88xx.cpp` 的 `fprintf`），无法通过 `Logger::set_level()` 关闭。当前 `wsdr-webd` 默认将 fd 2 重定向到 `/dev/null`，仅保留自身 `wsdr-webd:` 日志；排障时可在 `ExecStart` 末尾追加 `--upstream-log` 临时恢复，并配合 journald 限速：

```bash
# 1. 查看自身日志与链路计数（正常应只有启动行，无 stream: 刷屏）
journalctl -u wsdr-webd -n 30 --no-pager

# 2. 查看实时状态中的 drops / stale / restarts / rxdma_stalls
TOKEN=$(sudo cat /etc/wsdr-webd/token)
watch -n 2 "curl -s -H 'Authorization: Bearer $TOKEN' -X POST \
  http://127.0.0.1:8080/api/cmd -d '{\"cmd\":\"status\"}'"

# 3. 核对流线程实时调度优先级（注意：主线程为 SCHED_OTHER 属正常，
#    上游 raise_worker_priority() 只在 libusb 流线程内部调用 SCHED_FIFO 10）
ps -eLo pid,tid,cls,rtprio,ni,comm | grep -i wsdr-webd  # 期望有一个线程 cls=FF、rtprio=10
systemctl show wsdr-webd -p AmbientCapabilities -p CapabilityBoundingSet -p LimitRTPRIO
cat /sys/module/usbcore/parameters/usbfs_memory_mb      # 默认 16；升到 20/40 MS/s 建议 >= 64
lsusb -t | grep -i '5000M'          # 期望 SuperSpeed 直连根 xHCI，不经 Hub

# 4. 若上游日志仍过多，可临时按速率限制 journald（systemd 单元已默认配置）
# LogRateLimitIntervalSec=10s / LogRateLimitBurst=30
```

- **日志刷屏已被抑制 ≠ 链路已恢复**：`drops`/`restarts` 计数仍会从 `status` 暴露。若 10 MS/s 下仍持续增长，按 10.2 节更换后置 USB 3 口、短屏蔽线并核对流线程实时权限。
- **Web 前端控制**：浏览器可在「速率档位」中临时选择 20/40 MS/s 做对比测试；刷新页面后服务默认 `--rate` 会重新生效。

### 10.4 40 MS/s 连续流的三个必要条件

40 MS/s 双路径约 319 MB/s，bank 间隔约 0.2 ms，是 RTL8812BU 最严苛的连续档位。上游 `FINDINGS` 与 `receiver.cpp` 给出的三个必要条件必须同时满足：

| 条件 | 配置 / 判据 | 依据 |
|---|---|---|
| **posted URB 深度** | `--depth 512`（8 MiB；可升至 768/1024） | 每 URB 约 16 KiB，512 个约 20 ms 容错；上游实测 40 MS/s 下 256 丢 2.0–2.7%，512 仅 0.003–0.14%；默认 256 不足 |
| **内核 usbfs 预算** | `usbcore.usbfs_memory_mb >= 64`（默认 16 MiB） | 512 URB = 8 MiB 虽在 16 MiB 内，但 768/1024 及同机其他 USB 设备会挤占；预算不足时 `receiver: usbfs memory ran short` 并退回最少 64 URB |
| **流线程实时优先级** | `SCHED_FIFO 10` 或 `nice -10` | 上游实测满 CPU 负载下普通优先级单次被抢占可达 24 ms，直接触发芯片侧 deadline 丢 bank；服务已配 `CapabilityBoundingSet`/`AmbientCapabilities=CAP_SYS_NICE`、`LimitRTPRIO=20`、`Nice=-10` |

```bash
# 临时提高 usbfs 预算并验证（永久：内核 cmdline 加 usbcore.usbfs_memory_mb=64）
echo 64 | sudo tee /sys/module/usbcore/parameters/usbfs_memory_mb

# 重启后核对 40 MS/s 与 depth 生效
TOKEN=$(sudo cat /etc/wsdr-webd/token)
curl -s -H "Authorization: Bearer $TOKEN" -X POST http://127.0.0.1:8080/api/cmd -d '{"cmd":"status"}'
# 期望：rate_sel=1, fs=40000000.0, depth=512, superspeed=true, restarts=0, rxdma_stalls=0

# 确认流线程已获得实时优先级
ps -eLo pid,tid,cls,rtprio,ni,comm | grep -i wsdr-webd
```

若三项均满足而 `drops` 仍持续增长，则瓶颈在主机 xHCI 端口或 CPU：换主板后置 USB 3 口与短屏蔽线，并排查同机 USB 3 设备争用；40 MS/s 连续流场景下不建议再叠加扫频（`sweeping=true` 每次换频带来约 21 ms 中断）。

### 10.5 40 MS/s 下 `drops` / `stale` 计数判读与排障

40 MS/s 时每个 bank 为 64 KiB（8192 个 IQ 样本），周期 **204.8 µs**，即 **4882.8 bank/s**。USB 3 下芯片侧约 180 µs 完成一个 bank 的 C2H 投送，只剩约 20 µs 余量（`guard_us=4`），因此这两个计数是 40 MS/s 最敏感的链路指标。上游 `receiver.h` / `stream88xx.cpp` 的定义与健康判据如下：

| 字段 | 含义（自 `open` 累计，不随 stream restart 清零） | 40 MS/s 健康判据 |
|---|---|---|
| `banks` | 成功交付的 bank 数 | 持续线性增长，约 4880/s |
| `drops` | `drop_late` 触发的 bank 丢弃：主机收集过晚、芯片 deadline/overrun、trailer seq 跳跃；对应 IQ 空洞 | 30 s 增量 ≈ 0；上游 60 s / 292794 bank 实测为 0 |
| `stale` | 芯片在 ADC 完全覆盖 bank 之前就发出，含旧环形缓冲或描述符/哨兵；本服务 `on_bank()` 会丢弃该 bank，不进入频谱 | 30 s 增量 ≈ 0；上游 40 MS/s 实测 0/293k |
| `restarts` | stream fault 重启次数；`error` 约 100 ms 后被首个干净 bank 清除，须看 `last_fault` | 0 |
| `ship_max_us` | 当前 run 最慢 bank 的投送耗时 | ≤ 180 µs（USB 3 C2H 引擎上限） |
| `rxdma_stalls` / `rxdma_pulses` | packet 超时且 C2H 请求仍 pending 的次数 / 芯片自愈脉冲次数 | 0 / 0 |

**必须先测增量，不要把启动瞬态当成稳态故障**（`drops=6209, stale=2864, banks=21266` 对应约 5.6 s 的流时间，且含 `restarts=1` 的启动故障）：

```bash
TOKEN=$(sudo cat /etc/wsdr-webd/token)
for i in 1 2; do
  curl -s -H "Authorization: Bearer $TOKEN" -X POST http://127.0.0.1:8080/api/cmd \
    -d '{"cmd":"status"}' | python3 -c 'import sys,json; d=json.load(sys.stdin); print({k:d.get(k) for k in ("banks","drops","stale","restarts","rxdma_stalls","rxdma_pulses","last_fault","ship_max_us","depth","fs")})'
  [ "$i" = 1 ] && sleep 10
done
```

健康标准：10 s 内 `Δbanks ≈ 48800`，`Δdrops / (Δbanks + Δdrops) < 0.1%`，`Δstale / Δbanks < 0.1%`，`Δrestarts = 0`。

**`ship_max_us` 的决定性判据**：`ship_max_us` 是本次 run 中最慢 bank 的 C2H 投送耗时，上游以 `kShipUsb3Us = 180 µs` 作为 USB 3 引擎上限（`skip_late_us = 204.8 - 4 - 180 ≈ 20.8 µs` 据此计算）。40 MS/s 的 bank 周期仅 204.8 µs：

- `ship_max_us ≤ 180 µs`：链路达到引擎上限，`drops`/`stale` 应接近 0；若仍有大量丢弃，优先查实际 posted depth 与调度延迟。
- `180 < ship_max_us ≤ 204.8 µs`：芯片跳过阈值校准偏乐观，会出现少量 stale，可通过提高 `usbfs` 预算、降低主机负载改善。
- `ship_max_us > 204.8 µs` 且 `drops`/`stale` 稳定按百分比增长：单个 bank 的投送已超过一个完整 bank 周期，属于宿主 xHCI / USB 3 链路的**硬吞吐瓶颈**；`restarts=0`、`rxdma_stalls=0`、`last_fault=""` 同时成立时，说明并非瞬时故障，而是持续过载。此时应先做 20 MS/s A/B 验证（bank 周期 409.6 µs），再决定是否换端口/控制器，或将该档位作为连续监测上限。

若增量仍高，按下列顺序定位（不要直接降速了事）：

1. **核对实际 posted URB 深度**：`status.depth` 显示的是**请求值**，不是实际提交数。若 `usbcore.usbfs_memory_mb=16` 且同机还有其他 USB 设备，`InOrderReader` 可能因 `NO_MEM` 退至最少 64 URB（仅 ~2.6 ms 缓冲，必然大量丢 bank）。执行 `echo 64 | sudo tee /sys/module/usbcore/parameters/usbfs_memory_mb` 并在内核 cmdline 固化 `usbcore.usbfs_memory_mb=64`；临时加 `--upstream-log` 可看到 `receiver: usbfs memory ran short`。
2. **读 `last_fault` 与 `ship_max_us`**（需升级至含诊断字段的构建）：`deadline` / `overrun` / `skipped by the chip` 表明主机或 xHCI 投送慢；`ship_max_us` 明显超过 180 µs 表明链路/端口受限。
3. **主机实时性**：确认流线程 `FF/10`（主线程 `TS/-10` 属正常）；再排除 CPU 降频与深 C 状态导致的唤醒延迟，可测试 `cpupower frequency-set -g performance`、内核参数 `intel_idle.max_cstate=1 processor.max_cstate=1`，并避免同机高 I/O 负载。
4. **物理链路**：仅用主板后置根 xHCI USB 3 口、短屏蔽线，不经 Hub/前置面板/转接头，拔除同控制器其他 USB 3 设备；`lsusb -t` 确认 `5000M`。
5. **阶梯验证**：用 `--rate 2`（20 MS/s）复测 30 s；若 20 MS/s 仍持续增长，基本可判定为宿主机 xHCI/线缆瓶颈而非配置问题。40 MS/s 应在上述条件全部确认后再启用。

**实机 A/B 结论（R2WP，RTL8822B，USB 3 直连根 xHCI，`depth=512`，流线程 `FF/10`）**：

| 档位 | 观测窗口 | `Δbanks` | `Δdrops` | `Δstale` | `Δrestarts` | `ship_max_us` | 结论 |
|---|---|---:|---:|---:|---:|---:|---|
| 40 MS/s (`rate_sel=1`) | ~4 min | 831873 | 186980 (18.4%) | 111787 (12.3%) | 64 | 290.0 | 持续过载，`last_fault` 为 `trailer seq ... != ...: too many banks dropped` |
| 20 MS/s (`rate_sel=2`) | ~13 s | 31973 | **0** | **0** | **0** | 294.0 | 完全干净 |

注意 `ship_max_us` 是 **per-run 重置**（每次 stream run/restart 清零），因此 294.0 µs 来自当前 20 MS/s run 而非历史残留。这说明该宿主机单 bank 投送耗时固定约 290 µs，高于上游实测的 USB 3 引擎上限 180 µs 约 61%；20 MS/s 的 409.6 µs 周期尚有约 115 µs 余量故能稳定，而 40 MS/s 的 204.8 µs 周期无法容纳。

处置顺序：先按上条 1/3/4 将 `usbfs_memory_mb` 升至 ≥64、确认实际 posted depth 为 512、排除 CPU 降频与线缆问题，再回测 40 MS/s 的 10 s 增量与 `ship_max_us`。实测 `usbfs_memory_mb=64`、`depth=512`、`FF/10` 均已满足时 40 MS/s 仍稳定复现 18.4% `drops`、13.3% `stale`、`ship_max_us≈290 µs`，**最后一个软件变量已排除**，故该宿主机当前 USB 3 路径的 40 MS/s 属硬件上限；长期连续监听应将 `wsdr-webd.service` 固定为 `--rate 2 --depth 512`，40 MS/s 需更换 xHCI 控制器或宿主机（验收标准：实测 `ship_max_us ≤ 180 µs`）。

**复测确认（从 20 MS/s 切回 40 MS/s）**：约 14.5 s 内 `Δbanks=70587`、`Δdrops=15910 (18.4%)`、`Δstale=9355 (13.3%)`、`ship_max_us=288–290 µs`，与首次 40 MS/s 测试完全一致，且 20 MS/s 期间为零丢数。由此可排除速率切换瞬态，确认是端口/链路的固定单 bank 投送耗时（约 290 µs ≈ 226 MB/s 有效吞吐，约为 USB 3 5 Gbps 理论上限的一半）所致。

**换 USB 3 口后的最终验证**（`usbfs_memory_mb=64`、`depth=512`、`FF/10` 全部满足，服务重启后约 16.2 s）：`Δbanks=79238`、`Δdrops=30356 (27.7%)`、`Δstale=13257 (16.7%)`、`Δrestarts=40`，`ship_max_us=287–288 µs`，`last_fault` 出现 `framing: ... (the trailer after 2 of 4 data parts)` 与 `trailer seq ... != ...: too many banks dropped`。新端口反而更差，但单 bank 投送耗时仍锁定在 ~288 µs，说明瓶颈在宿主机 xHCI 控制器本身而非某个端口。**至此软件与端口层面的手段已穷尽，40 MS/s 判定为该宿主机的硬件上限**；本仓库 `wsdr-webd.service` 已固定为 `--rate 2 --depth 512`（20 MS/s 零丢数）。

若业务必须 40 MS/s，需更换 xHCI 控制器或宿主机：优先 Intel/现代 xHCI 的 PCIe USB 3 控制器，避免使用 USB 3 Hub、前置面板或低端 ASMedia/VIA 控制器；新平台验收以连续 30 s `ship_max_us ≤ 180 µs`、`drops`/`stale`/`restarts` 为零为准，通过后再改回 `--rate 1`。

**关于 CPU 优先级调整的边界**：上游 `raise_worker_priority()` 在 `Receiver::worker()` 中将 libusb 事件循环线程设为 `SCHED_FIFO 10`（且「只升不降」：若进程已由 `chrt -f N` 启动且 `N ≥ 10`，则保留不降级）。因此：

- 仅调 `Nice=` 或提高 `LimitRTPRIO` **不会**提升流线程优先级——`nice` 对 RT 线程无效，而上游硬编码 10；`Nice=-10` 只作用于主/DSP/HTTP 线程。
- 若怀疑 xHCI 中断延迟或 CPU 降频/深 C 状态有贡献，可做一次有明确判据的 A/B（不改变长期配置）：固定 `performance` 调频策略，并以 `chrt -f 20` 前台启动服务 30 s 后测 40 MS/s 的 `ship_max_us` 与 `drops`/`stale` 增量。
- **实测结果（R2WP）**：全部 4 个线程提至 `FF/20` 后约 29 s 内 `Δbanks=141565`、`Δdrops=38669 (21.5%)`、`Δstale=21547 (15.2%)`、`Δrestarts=5`、`ship_max_us=285→291 µs`，与 `FF/10` 基线（18.4–27.7%、287–291 µs）无实质差异。**CPU 实时优先级已排除**；再叠加 `performance` 调频后亦未改变 `ship_max_us` 量级，最终确认是 USB 3/xHCI 吞吐上限，无需再调优先级。注意该机 `xhci_hcd` 为单 MSI 向量（`0000:00:14.0`），全部 USB 3 中断集中在 CPU0，`intel_idle.max_cstate=9`；若需彻底排除深 C 状态才考虑 `intel_idle.max_cstate=1` 重启验证，但预期不改变结论。

**带宽交叉验证（同一 xHCI 上的 USB 存储 `dd`）**：40 MS/s 连续流需要 `40e6 × 8 B = 320 MB/s` 的持续 bulk-IN（含每 bank 5×24 B 描述符开销约 0.18%）；20 MS/s 仅需 160 MB/s。实测同机 USB 存储 `dd if=/dev/sdb3 of=/dev/null bs=1M iflag=direct` 顺序读上限 **273 MB/s**（`conv=fdatasync` 写 165–205 MB/s），而 RTL8812BU C2H 有效吞吐 `65536 B / 290 µs ≈ 226 MB/s`。两者均低于 320 MB/s、且均高于 160 MB/s，与 `ship_max_us` 判据完全吻合，进一步确认瓶颈在控制器级 bulk-IN 带宽而非某个设备或软件栈。核对设备是否同控制器可用 `lsblk -d -o NAME,TRAN,MODEL /dev/sdb` 与 `lsusb -t`。

---

---

## 11. 安全与合规边界

1. **网络暴露**：服务提供完整射频控制能力，必须置于可信内网；`--bind` 限定内网地址，防火墙只放行管理网段；**禁止直接暴露到公网**。建议启用 Caddy HTTPS 与 `--allow-host` / `--allow-origin`。
2. **凭据管理**：token 存于 `/etc/wsdr-webd/token`（0600），不写入命令行、URL、前端源码或日志；定期 `openssl rand -hex 32` 轮换并重启服务。
3. **被动接收边界**：`wsdr-webd` 仅接收，不发射、不关联 AP、不发送 802.11 帧；频谱行不含 Wi-Fi 载荷、SSID 或 MAC（与 `wsdr-studiod` 的 `/ws/view` 同级别）。仍应仅监测自有设备或依法可监测的信号，不得解析或传播他人通信内容。
4. **GPL-2.0 合规**：二进制对外分发须随附 `LICENSE-wifi-sdr.txt`、`LICENSE-devourer.txt`、`NOTICE.txt` 及对应源码获取方式；个人在自有宿主机部署不受影响。

---

## 12. 后续扩展

- **IQ 录制**：当前服务刻意不落盘；如需录制，可在 `Service` 中接入 `wsdrcore` 的 `Recorder`（SigMF / pk48），按 40 MS/s 双通道 320 MB/s（pk48 约 113 MB/s）单独规划磁盘与环形缓冲，并增加磁盘容量鉴权。
- **Wi-Fi / ELRS 元信息**：如需帧级观测或 ELRS 链路显示，可复用 `wsdr-studio` 的 `studio_core`（`wifi.cpp` / `elrs.cpp`），但须重新评估隐私与合规边界。
- **多机集中调度**：若采集节点超过一台，可评估官方 `wsdr-node` + Hub Fleet（TCP/UDP 8090，X25519 配对）；其管理端是 Hub 桌面应用，如需统一 Web 管理仍需在本服务上扩展节点聚合层。
