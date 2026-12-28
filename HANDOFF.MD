# 远程协助 fork 交接

## 目标

在 TailRemote 上加临时远程协助：对方报连接码，我在网页输入即可控制。原有功能不变，改动尽量独立，方便 rebase 上游。

## 结构

| 位置 | 内容 |
| --- | --- |
| `assist/relay` | VPS 服务：登录、连接码、API 隧道、内嵌 STUN/TURN（pion） |
| `assist/portal` | 协助网页；`viewer.js` 由 relay 注入官方网页，给 WebRTC 加上 TURN |
| `windows/assist` | 协助控制器（`Assist.cpp`，在 host 进程里）、隧道、协助文案 |
| `windows/panel` | 主界面多一个“远程协助”标签，沿用原卡片样式；只通过本机 `/api/assist` 和 host 通信 |
| `tailrtc/src/ice_srflx.c` | 用媒体 socket 查询公网地址 |
| `assist/e2e`、`assist/devhost` | 端到端测试；devhost 用真实引擎冒充 Windows 端 |

对上游文件的改动只有：`tailrtc` 的 CMake 和头文件，`windows/` 下的 `CMakeLists.txt`、`build.ps1`、`Host.cpp/h`、`Session.cpp/h`、`Updater.cpp`、`panel/*`。`web/` 不改。

## 分支

`main` 只跟 `upstream/main` 快进，功能在 `assist`。更新：`git fetch upstream`，快进 `main`，再 `git rebase main`。上游自动关闭外部 PR，不要向它提交。

## 坑

- 协助必须做在主界面里、只有一个 exe、不弹窗、不改原界面的样子。独立窗口和第二个 exe 的方案已被否决。
- 域名不进源码（仓库公开）。编译时由 `TAILREMOTE_ASSIST_SERVER` 注入，Actions 里是 Secret `ASSIST_SERVER`；为空则不显示协助标签。
- 公开仓库的 Actions 产物任何登录用户都能下载，所以安装包用 Secret `ASSIST_PACKAGE_KEY` 加密后才上传，解密命令写在 `assist.yml` 里。密钥只保存在本机，不进仓库。
- 提交用 GitHub noreply 邮箱，不要把真实邮箱推到公开仓库。
- `pion/stun` 旧版会被一个畸形包打崩（GO-2026-6163）。CI 会跑 `govulncheck`，报漏洞就升级依赖。
- 允许之后才会在 host 进程里另起一个只监听 127.0.0.1 的 `serve()`，有自己的口令和会话，不碰常规 host。它不能恢复常规 host 改过的分辨率。
- 等待连接码或请求时，host 靠界面轮询判断界面还在，10 秒没消息就作废连接码。所以最小化时也要继续轮询。
- “复制”和“允许”是同一个位置的按钮，请求到达后 700 毫秒内的点击会被忽略，焦点落在“拒绝”。
- 对方装的是完整的 TailRemote，会有它的默认行为：开机自启、局域网直连默认开启。
- 官方更新源会把 fork 覆盖成没有协助功能的版本，`checkForUpdates` 已停用官方源，rebase 时保留。
- 对方电脑不可信。网页文件由 relay 提供，不能从对方电脑转发；`/api` 响应要去掉 Cookie 并加 `CSP: sandbox`，否则对方能在已登录的域名里执行脚本。
- TURN 必须拒绝内网、回环和本机公网 IP，否则会变成访问 VPS 内部服务的跳板。
- TURN 协议本身只在建立和续期时核对账号，会话结束后已建好的中转还会继续到过期。`turn.go` 记录每个中转端口属于哪次会话，结束时直接关掉，由 `TestTURNCredentialsEndWithSession` 守着。
- 官方网页的 offer 不带候选地址，跨 NAT 打不通。`viewer.js` 会等到收集完再返回。
- 隧道帧格式有两份实现：`assist/internal/tunnel` 和 `AssistTunnel.cpp`，要一起改。
- 持有 `hub.mu` 时不能写网络，对方卡住会拖住所有人。
- Windows 上 `shutdown()` 不一定能唤醒阻塞的 `recv()`，隧道用 `WSAPoll` 轮询。
- 换 DNS 服务商后 `.top` 可能残留旧 DS 记录，公共 DNS 会返回 SERVFAIL。用 `dig DS 域名` 核对。
- PowerShell 的 `Start-Process` 会在参数末尾多加一个空格，`--host ` 匹配不上，程序会按普通启动处理：电脑上装了原版就重新启动原版服务，然后自己退出（退出码 0）。脚本里用 `ProcessStartInfo` 且 `UseShellExecute=$false`。
- `Start-Process -WindowStyle Hidden` 会把子进程的 WinForms 窗口一起藏起来，远程键鼠会落到后面的真实窗口。测输入前先确认测试窗口可见、已被点中。
- 直接运行没安装的程序没有防火墙放行规则（规则按程序路径建），同一局域网内也会退到中转，不能拿来判断直连。
- 控制端开着 TUN 类代理时，发往对方的 UDP 会从代理出口出去，和 STUN 查到的地址对不上，可能打不通而走中转。
- CI 的端到端测试只检查键鼠消息已发出，没有检查对方电脑真的收到输入。
- `viewer.js` 必须用 `bundlePolicy: 'max-bundle'`。否则浏览器给每条轨道各收集一组地址，实际只用第一组，而 offer 一凑齐就发，可能只带上没人用的端口，要等 15 秒重连才通。
- 原版的连接路径指标来自 Tailscale，协助会话里是空的。`viewer.js` 按实际候选类型填 `networkPath`：中转为 `peer-relay`，直连为 `direct`（浮窗只在中转时显示，设置面板两种都显示）。

## 测试

```sh
(cd assist && go test -race ./...)
node assist/e2e/assist.mjs --relay <relay> --host <devhost> --engine <enginehost> --video <h264> [--relay-only]
```

`.github/workflows/assist.yml` 编译 Windows 版，并用真实程序跑同一套端到端测试（`panel.ps1` 通过 UI Automation 点主界面），并上传界面截图。

## 状态（2026-12-28）

- relay 已部署到自己的服务器并通过公网实测（直连和强制 TURN 都是 60 fps、零丢包）。部署细节、回退和登录信息在服务器自己的私有运维目录，不写在这里。
- Windows 版已用 MSVC 编译，单元测试和界面测试通过，安装包约 550 KB。端到端结果看 `assist` 分支最新一次 Actions。
- 真实 Windows 电脑（与控制端同一局域网）上，出码、请求、允许、出画面、结束都通过；画面走的是中转，约 30 fps、延迟约 400 ms。键鼠输入已验证。没验证的是真实异地直连。
- 首帧偶尔要 20 多秒（真机约一半概率）已定位并修复，见“坑”里的 max-bundle；修复后对线上 relay 连测 6 轮都一次连通。真机还没用修复后的网页复测。
- 真机重连时出现过一次 `/api/offer` 404，原因未查明。
- relay 中转端口要避开系统临时端口（Linux 默认 32768 以上），否则流量统计和防火墙会误伤其他连接。
