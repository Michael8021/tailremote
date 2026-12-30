# 远程协助 fork 交接

## 目标

在 TailRemote 上加临时远程协助：对方报连接码，我在网页输入即可控制。原有功能不变，改动尽量独立，方便合并上游。

本仓库公开，这份文档也是。不写域名、IP、邮箱、个人网络和所在地，这些放在仓库外的私有运维目录。

## 从哪里看起

- 改代码：先看下面的结构，再看“坑”里对应的一节。
- 觉得卡、延迟高：看“画面延迟”，先看试过什么，别重做。
- 上游出新版、换服务器：看“分支和部署”。
- 发布：推送，等 Actions 全绿，`deploy.sh <配置> update`，真机测一遍。

## 结构

| 位置 | 内容 |
| --- | --- |
| `assist/relay` | VPS 服务：登录、连接码、API 隧道、内嵌 STUN/TURN（pion） |
| `assist/portal` | 协助网页，`get.html`、`get-mac.html` 是下载和分步图解，relay 按浏览器报的系统选一个；`viewer.js` 由 relay 注入官方网页，给 WebRTC 加上 TURN |
| `windows/assist` | 两个系统共用的 C++：状态机（`AssistController`）、隧道、绕行、打洞（`AssistRoute`）、文件。只有 `Assist.cpp`、`AssistSocket.cpp` 是 Windows 专用 |
| `macos/Sources/AssistCore` | 直接编译上面那些文件，加 Mac 的 WebSocket 和给 Swift 用的 C 接口。改协议只改一处 |
| `macos/Sources/TailRemote/Assist` | 会话期间的第二个 host、主窗口的“远程协助”卡片、文案（和 `Assist.cpp` 里的保持一致） |
| `windows/panel` | 主界面多一个“远程协助”标签，沿用原卡片样式；只通过本机 `/api/assist` 和 host 通信 |
| `assist/relay/detour.go`、`windows/assist/AssistDetour.cpp` | 对方网络封 UDP 时，媒体改走 WebSocket |
| `assist/portal/files.js`、`windows/assist/AssistFiles.cpp`、`AssistBridge.cpp` | 直连时文件不经过 VPS；`AssistBridge` 也是 VPS 隧道用的流转发 |
| `windows/assist/RouterPort.c`、`AssistRouter.cpp` | 请对方家里的路由器临时开端口（UPnP） |
| `tailrtc/src/ice_srflx.c` | 用媒体 socket 查询公网地址，会话中也能重查 |
| `assist/deploy` | 装新服务器、更新、回退；真实地址只写在仓库外的配置里 |
| `assist/e2e`、`assist/devhost` | 端到端测试；devhost 用真实引擎冒充 Windows 端；`latency` 测画面延迟 |

其余是对上游文件的小改动，用 `git diff --stat --diff-filter=M main assist` 看清单。`web/` 只改了两行（`overlay.js`、`panel-stream.js`），让浮窗能在 Peer relay 后面显示原因。

## 分支和部署

`main` 只跟 `upstream/main` 快进，功能在 `assist`。上游自动关闭外部 PR，不要向它提交。

`upstream.yml` 每天在 GitHub 上查上游有没有新版，有就让任务失败（会发邮件），日志里写明能否直接合并、哪些文件冲突。`assist` 是默认分支时它才会定时运行。

### 升级到上游新版本

1. `git fetch upstream`，快进 `main`，在 `assist` 上 `git merge main`。不用 rebase：提交已有几十个，同一处冲突要重复解很多次。冲突多半在 `tailrtc/src/sctp*.c/h`、`Session.cpp` 和 `panel/*`。把现在的改动套到 v2.5.0 上试过，冲突 3 个文件，都在 SCTP；套到 v2.4.0 上冲突 13 个。越早跟越省事，不要攒几个大版本。
2. 解冲突时保留“坑”里写了原因的改动，尤其是停用官方更新源。上游网页加了内联脚本或外部资源时改 `serveWeb`。
3. 推 `assist`，Actions 全绿才算好，先看 `nat` 任务里的两步 Latency。版本号由 `assist/version.sh` 生成：`2.5.1+56` 是官方 2.5.1 加本 fork 的 56 次提交，合并上游后自动从头数。要完整历史，浅克隆只得到官方版本号。
4. `assist/deploy/deploy.sh <配置> update`。
5. 真机连一次，看直连、传文件和结束。

### 换服务器或再部署一套

代码不绑定服务器，地址都是 `relay` 的启动参数（`relay -h`）。

- **域名不变**：exe 只认域名，不用重新构建，发出去的 exe 继续能用。把 DNS 的 A 记录指到新 IP 即可，不能套 CDN，因为 STUN/TURN 用同一个域名直连。
- **换域名**：改 Actions Secret `ASSIST_SERVER`，重新构建，旧 exe 作废。Secret `ASSIST_PACKAGE_KEY` 不用变。
- 全新的 Debian 或 Ubuntu：把 `assist/deploy/example.env` 复制到仓库外面填好，运行 `deploy.sh <配置> install`。它装 Nginx 和证书、建用户和服务、开 ufw，第一次会打印一把密钥，手动加进 Google Authenticator 之类的应用。证书要等 DNS 指过来才能签，没指好时会停下，指好再跑一遍即可。云厂商自己的防火墙要手动放行 TCP 80、443、3478，UDP 3478、30100–30140。
- 3478 和 30140 写死在程序里（`AssistRoute.cpp`），不能改。
- `update` 用当前提交构建 relay 和网页，从 Actions 取同一份代码的 exe 和 Mac 版，换上后从公网核对，不对就自动退回；relay 没变就不重启。重启会中断正在进行的协助。`rollback` 回到上一次更新之前。服务器上的 Nginx 和 systemd 配置只有 `install` 会写，`install` 不碰不是它写的配置。
- 脚本由 CI 的 `deploy` 任务在干净的 Ubuntu 上验证：安装、更新、坏版本自动退回、手动退回。没有验证的是真实域名签证书那一步。
- 不用脚本、自己配反向代理时，照 `assist/deploy/nginx.conf` 改，它每一条都有用处。

## 坑

### 产品（用户定的，不要改回去）

- 协助必须做在主界面里、只有一个 exe、不弹窗、不改原界面的样子。独立窗口和第二个 exe 的方案已被否决。
- 报连接码就是同意，不再弹“允许”（用户决定）。安全靠：码只能用一次、10 分钟过期、只有登录过的网页能输、每分钟限次数。连上后 host 进程里才会另起一个只监听 127.0.0.1 的 `serve()`，有自己的口令和会话，不碰常规 host。它不能恢复常规 host 改过的分辨率。
- 协助网页谁都能打开，登录前只放产品名、输入框和下载链接，不显示电脑名、在线状态之类的信息。风格是简洁、靠左、跟随系统深浅色，输满 6 位自动提交；用户否决过黑底居中卡片那种模板样子。
- 发给对方的链接是 `/get`：自动开始下载，同时照着步骤画出要点哪里。图是 `get.html` 里用 HTML 画的，文字和位置照抄主界面，改了主界面（标签名、按钮名、布局）要一起改，拿 CI 的 `zh-*.png` 截图对照。UAC 在打开 exe 时弹（普通账户在点“获取连接码”时弹），按钮是“是”，不是“允许”；没签名所以还要讲 SmartScreen 的两步。`/download` 仍是文件本身。
- 断开感知：relay 给每个打开的桌面页编号，`viewer.js` 在 `pagehide` 时上报，最后一页关掉就立即结束会话。刷新不算离开，因为浏览器拿到新页面后才卸载旧页面。网页崩溃或断网没有上报时，由 host 在 60 秒没有会话后结束。不要再加长保留时间，用户明确不要。
- 连上时主界面只浮到最前一次，不抢焦点，也不闪。以前用 `FLASHW_TIMERNOFG`，对方不点窗口就会让窗口和任务栏图标一直闪，用户嫌烦，已去掉。
- relay 仍保留 `deny` 和等待超时，是为了兼容已经发出去的旧版。
- 对方用的是完整的 TailRemote，会有它的默认行为：没装 Tailscale 时局域网直连默认开启。开机自启只在安装版有，默认开（用户决定）。已经设过的电脑不变。

### 仓库公开、发布

- 域名不进源码（仓库公开）。编译时由 `TAILREMOTE_ASSIST_SERVER` 注入，Actions 里是 Secret `ASSIST_SERVER`；为空则不显示协助标签。
- 公开仓库的 Actions 产物任何登录用户都能下载，所以安装包和单 exe 用 Secret `ASSIST_PACKAGE_KEY` 加密后才上传，解密命令写在 `assist.yml` 里。密钥只保存在本机，不进仓库。
- 提交用 GitHub noreply 邮箱。新克隆后先 `git config user.email <noreply 地址>`，推送前用 `git log --format=%ae main..` 核对。推错后强推覆盖不算删除：旧提交仍能按编号打开，只有 GitHub 客服能清掉。
- GitHub 会因用量暂停 fork 的 Actions（2026-12-29 遇到）：推送后没有任务，手动触发报 422 “Actions has been disabled”，而设置接口仍显示已启用。要由仓库主人在网页的 Actions 标签里重新启用，再手动触发一次。所以攒一组改动再推，不要每改一处就推。
- 只推 `assist` 和 `main`，不要用 `git push --mirror`：编辑器会在本地 `refs/` 下存检查点，里面有域名写进源码时的旧内容。
- 官方更新源会把 fork 覆盖成没有协助功能的版本，`checkForUpdates` 已停用官方源，合并时保留。Mac 的在 `Updater.swift`。
- Mac 版：先 `tailrtc/scripts/build_mbedtls_min.sh`，再 `macos/build.sh --release`。
  - 给 `tailrtc/src` 加 C 文件时，要在 `macos/Sources/CTailRTC` 加对应的 `rtc_*.c`，否则只有 Mac 链接失败。Actions 的 `macos` 任务会查出来。
  - 临时签名每次换版本都要重新授权屏幕录制和辅助功能。所以构建后再跑 `assist/deploy/macsign.sh <app> <证书目录>`，用固定的自签名证书签。证书在仓库外单独的钥匙串里，不用设为受信任；`codesign --keychain` 找不到它，必须临时放进钥匙串搜索列表。证书丢了就要重新授权一次。
  - 给别人的 Mac 版没有公证，首次打开会被拦，要到“系统设置 → 隐私与安全性”点“仍要打开”。只有付费开发者账号能去掉这一步。只有 Apple 芯片版。
  - `deploy.sh` 配了 `MAC_SIGNING` 就在本机用自签名证书签好再上传，私钥不交给 GitHub。
  - 不在“应用程序”文件夹里运行时不登记开机自启。
  - 本机命令行工具的 `usr/include/c++/v1` 是残留的空壳时，C++ 会报 `cstdint not found`：把 `CPLUS_INCLUDE_PATH` 和 `OBJCPLUS_INCLUDE_PATH` 设成 `$(xcrun --show-sdk-path)/usr/include/c++/v1`。
- 单 exe 由 `windows/portable.ps1` 把发布 ZIP 里压缩过的网页和许可证写进 exe 资源，`Server::embedded` 读取。浏览器可能把它存成 `TailRemote (1).exe`，所以重新启动自己要用 `executablePath()`，不能写死文件名。
- 未签名的自解压安装包会被 Defender 按 `Wacatac.H!ml`（机器学习误报）隔离，官方版有签名。给别人用先发单 exe 免安装版，或签名、向微软申诉。

### 安全

- 对方电脑不可信。网页文件由 relay 提供，不能从对方电脑转发；`/api` 响应要去掉 Cookie 并加 `CSP: sandbox`，否则对方能在已登录的域名里执行脚本。
- 桌面页有 CSP，内联脚本靠每次随机的 nonce 放行。上游网页若新增内联脚本或外部资源，要同步改 `serveWeb`，端到端测试会因页面报错而失败。
- 对方从“下载”文件夹直接运行 exe，旁边可能有恶意 DLL。链接参数 `/DEPENDENTLOADFLAG:0x800` 让静态依赖只从系统目录加载，新写的 `LoadLibrary` 也要带 `LOAD_LIBRARY_SEARCH_SYSTEM32`。
- TURN 的 TCP 端口限制总连接数和单 IP 连接数，并清掉空闲连接。否则陌生人开一堆空连接就能耗尽文件句柄，网页也会打不开。
- TURN 必须拒绝内网、回环和本机公网 IP，否则会变成访问 VPS 内部服务的跳板。
- TURN 协议本身只在建立和续期时核对账号，会话结束后已建好的中转还会继续到过期。`turn.go` 记录每个中转端口属于哪次会话，结束时直接关掉，由 `TestTURNCredentialsEndWithSession` 守着。
- 控制端也没有 UDP 时，TURN 要能把包发给 relay 自己的公网 IP。权限检查只看得到 IP，看不到端口，所以在 `relayConn.WriteTo` 里再按端口放行，只准发给这种 host 端口。不要放宽这里，否则又成了访问 VPS 内部服务的跳板。
- `pion/stun` 旧版会被一个畸形包打崩（GO-2026-6163）。CI 会跑 `govulncheck`，报漏洞就升级依赖。
- 登录只用动态密码（用户决定，不想记长密码），密钥在服务器的 `/etc/<名字>/login.key`，`relay -new-login-key` 可以生成新的。同一时刻有 3 个有效码，所以限次要紧：每 IP 15 分钟 10 次，全部来源合计每小时 60 次（登录成功过的 IP 不受合计限制，免得别人乱试把用户锁在外面；重启后清零），放宽前先算被猜中的概率。每个码只能用一次，在两台电脑上连着登录要等下一个码。
- 登录 12 小时有效，会话进行中由 `/assist/state` 轮询自动续期，Cookie 和服务端记录要一起续。

### 连接：先通

- 官方网页的 offer 不带候选地址，跨 NAT 打不通。`viewer.js` 会等到收集完再返回。
- `viewer.js` 必须用 `bundlePolicy: 'max-bundle'`。否则浏览器给每条轨道各收集一组地址，实际只用第一组，而 offer 一凑齐就发，可能只带上没人用的端口，要等 15 秒重连才通。
- 对方网络封 UDP 时，直连和 TURN 都用不了，因为 host 端只会发 UDP。STUN 1.5 秒没回应，host 就用连接密钥再开一条 WebSocket（同一个 `/assist/agent` 地址，首条消息 `type: media`），relay 分给它一个 UDP 端口，写进回答里当优先级最低的 `typ relay` 候选。每个数据报前面有 1 字节对端编号，两端实现要一起改：`detour.go`、`AssistDetour.cpp`、`devhost/detour.go`。本机引擎只看到回环地址，不用改引擎。
- 等待连接码时，host 靠界面轮询判断界面还在，10 秒没消息就作废连接码。所以最小化时也要继续轮询。
- 隧道帧格式有两份实现：`assist/internal/tunnel` 和 `AssistTunnel.cpp`，要一起改。
- 持有 `hub.mu` 时不能写网络，对方卡住会拖住所有人。
- Windows 上 `shutdown()` 不一定能唤醒阻塞的 `recv()`，隧道用 `WSAPoll` 轮询。

### 连接：再转直连

- 走中转时自动找直连：`viewer.js` 从第 12 秒起（控制端网络换端口时从第 2 秒起）每 15 秒做一次不带中转的 ICE restart，引擎保留旧路径和旧凭据，新路径通了才切。找不到时画面不受影响，也不占用 TURN。host 在 `/api/offer` 的回答里带 `iceRestart: true` 才会这样做，旧版 exe 不受影响。重协商借用原版的 `/api/sessions/{id}/audio`。端到端测试用 `--find-direct`，需要本机环境可以打洞，不要用改写首个 offer 的地址来模拟“只有中转”，那样中转也不通。
- 跨网打洞不能让对方电脑先把包发到控制端的 NAT：很多 NAT（移动网络实测如此）收到没发过包的对端来包后，会给控制端换一个外网端口，之前报的地址就失效，只能走中转。引擎前 4 秒的探测只用 TTL 4，刚好打开自己这边的 NAT；之后恢复正常 TTL。中转先连上也要继续探测直连地址（共 12 秒），否则切不过去。同一局域网和本机测试发现不了这个问题，改 ICE 后要真的跨网测。
- STUN 有两个端口（3478 和 30140，后者写死在 exe 里）。两次查到的外网端口不同，说明这一侧的网络每连一个地址就换端口。host 把两个地址都写进回答，`viewer.js` 靠候选的数量判断原因：没有是 UDP 被封，两个是限制直连。所以路由器端口的候选写成 `typ host`，不能写成 srflx。
- 请路由器开端口（UPnP）只在被控端做，全自动，浏览器做不到也不需要。`RouterPort.c` 是协议，`AssistRouter.cpp` 管时机：打开协助时找路由器，每次会话开一个端口，结束就关；租期 600 秒，中途续，程序崩了也会自己过期。只接受默认网关自己的回答；只支持永久规则的路由器（错误 725）不动它；路由器的外网 IP 和 STUN 查到的不同（运营商还有一层 NAT）时不开。找路由器的线程没人等它，等它会拖慢退出，下一次启动会失败。
- 猜端口：控制端网络换端口但按顺序往上数时，`viewer.js` 每轮找直连先查出当前数到几，在 offer 里加一行 `a=x-ports:<ip> <首>-<末>`，引擎 `tailrtc_open_toward` 朝这些端口各发一个 TTL 4 的包，只打开自己这边的路由器和防火墙，到不了对方网络，不像扫端口。每轮最多 512 个。端口随机变、对方路由器也不能开端口时，仍然只能中转。
- 控制端开着 TUN 类代理时，发往对方的 UDP 会从代理出口出去，和 STUN 查到的地址对不上，可能打不通而走中转。关掉代理后最多约 15 秒会自动切到直连。
- 上一条在 relay 地址设了绕过 TUN 时最难看出来：STUN 直连，查到的是真实地址，只有一个端口，以前浮窗会写“双方网络未能打通”。现在走中转时，`viewer.js` 的 `checkAddress` 会从同一个端口再问一次 Cloudflare 的 STUN，两边看到的地址不同就写“你的代理或网络限制直连”；它用单独的连接，不影响找直连，由画面统计触发，走中转时每 15 秒一次，直连后就不问了。测试里按 `__pcs.at(-1)` 取画面连接时，要先排除这种没有 TURN 的连接。人工排查时先在控制端 `route -n get <对方公网 IP>`，出口是 `utun` 就是它；代理出口恰好是 relay 那台 VPS 时，在 VPS 上抓发往对方的 UDP 也能看到。用户说代理关了，也要看 `scutil --nc list` 是否仍为 Connected，可能只关了系统代理或换了模式。
- 代理规则命中 DIRECT 也不够：Shadowrocket 的 DIRECT 会由它自己的 socket 转发，每个目标换一个随机端口，和 STUN 查到的仍对不上。不关代理的验证办法：`sudo route -n add -host <对方公网 IP> <本地网关>`，只让对方绕开 TUN。实测约 1 秒切到直连，删掉路由约 10 秒后退回中转。用户也确认过：完全断开 Shadowrocket 后能直连。
- ICE restart 之后 `iceGatheringState` 可能还停在上一轮的 `complete`，直接返回会发出不带地址的 offer。`gathered(pc, enough, true)` 会忽略这个旧状态。
- Windows 上 UDP 包 TTL 耗尽会让之后的 `recvfrom` 报 `WSAENETRESET`，引擎用 `SIO_UDP_NETRESET` 关掉了。
- 原版的连接路径指标来自 Tailscale，协助会话里是空的。`viewer.js` 按实际候选类型填 `networkPath`：中转为 `peer-relay`，直连为 `direct`（浮窗只在中转时显示，设置面板两种都显示）。
- 六位码协助浮窗里的 Peer relay 指 WebRTC TURN。排查时看浏览器选中的 ICE 地址对和局域网候选的收发记录。代理分流的 DIRECT 只决定出站路径，Tailscale 的 ping 和 DERP 状态也不能证明协助媒体走哪条路。

### 画面延迟

引擎各平台共用，直连和中转也共用，所以改一处到处生效。网页由被控端提供，更新被控端就够，控制端用浏览器时不用装东西。

**原因和现在的做法**

- 显示排队：每个视频包都带“最多攒多久”（playout delay）。官方填 20–350 ms 求稳，但只要上限不是 0，Chrome 就会排队，一次停顿后队列一直不空。现在固定 0/0（`tailrtc_update_playout_delay`）。代价是 100–300 ms 的长停顿会直接看到，以前被延迟盖住了。
- 大帧发得慢：官方在一次停顿后的 3 秒内只按目标码率的 1.4–1.75 倍发，234 KB 的帧要 280 ms。现在按测到的线速（`link_bps`）在 20 ms 内发完，真机拖动最慢 26 ms。只在丢包，或每个包都持续晚到时才慢发。
- 丢包后等重传：丢一个包要多等一个往返，后面的帧也跟着等。现在线路在丢包、又没有堵时，每帧画完 4 ms 后主动再发一遍（`send_repeats`），最近 10 秒没丢包就停。只用目标码率里剩下的部分；往返 30 ms 以上且持续丢包时，让编码器让出一半码率（`repeat_reserve`）。代价是丢包期间流量翻倍，走 VPS 也计费。
- 换路径后误判拥堵：直连断开、改走更远的中转时，多出来的距离会被当成排队，最长 20 秒。换对端地址时清掉旧的延迟基准（`tailrtc_bwe_on_path_change`）。
- 停一下再猛拖就冲过带宽：官方碰到上限后只记 2.5 秒，而且离上限很近时每秒仍涨 40% 以上，所以先冲过头、堵住、再降。现在 `tailrtc/src/bwe/capacity.h` 自己学线路上限，没有固定值，也没有开关：
  - 学：线路堵住时的实际送达速度就是带宽（BBR 的思路）。要求排队持续 150 ms 且还在正常送达，这样 Wi-Fi 停顿不会被当成带宽低。
  - 涨：离得远时快，到 93% 停住，稳定一段时间后再加速往上探（CUBIC 的曲线）。只有真的在大量发送才算稳定时间，空闲只按十分之一算，所以停一下不会忘，久了会慢慢放宽。
  - 探：探到堵了，下次等两倍时间（4 到 32 秒）；探到更快就恢复 4 秒。成组的包到得比上限快两倍以上时，早三倍去探。换路径就重新学。
  - 发：学到上限后，大帧也不快于它的 1.1 倍，否则会冲爆缓存小的路由器。
- Mac 的 H.265 在“开始动”和“停下”时各重建一次编码器，每次多一个约 1 MB 的关键帧。现在直接改运行中编码器的 `PrioritizeEncodingSpeedOverQuality`，停下时码率提到目标的 4 倍（不超过上限）补清晰度。Windows 没有这个问题。
- Mac 的 H.265 拖动时固定用“速度优先”，同样的画面多花三成流量还更糊，慢线路上就排队。现在目标码率低于 20 Mbps 时改用“质量优先”（`motionPrefersSpeed`），高于 24 Mbps 或编码快赶不上帧率时退回速度优先。M1 编码器、1536×960、真实文字、线路 17 Mbps，不含网络：滚动 12.2 → 7.7 Mbps，画质高 3 dB，发完一帧的 p90 从 60 降到 13 ms；线路 6.5 Mbps 时中位 393 → 100 ms。代价是每帧多编码约 3 ms。

**效果**（真实引擎到真实 Chromium，从发出到显示的中位，ms）

| 直连 | 官方 | 现在 | | 中转，单程 20 ms | 官方 | 现在 |
| --- | --- | --- | --- | --- | --- | --- |
| 局域网 | 23 | 5 | | 带宽充足 | 35–51 | 22–23 |
| Wi-Fi 停顿 | 61 | 12 | | 4 Mbps | 63–69 | 38–42 |
| 严重停顿 | 104 | 12 | | 丢包 1% | 40–75 | 23–24 |
| 跨地区 | 60 | 43 | | | | |
| 丢包 1% | 144 | 49 | | | | |
| 慢线路 | 33 | 23 | | | | |

卡住的时间占比（两帧间隔超过 100 ms 的部分）：

| 网络 | 只靠重传 | 再发一遍 |
| --- | --- | --- |
| 往返 80 ms，丢包 1% | 11.5% | 0.5% |
| 往返 80 ms，丢包 3% | 22% | 3% |
| 往返 200 ms，丢包 1% | 44% | 0% |
| 往返 14 ms，丢包 0.4% 且成串 | 3.2% | 0.9% |
| 限速 4 Mbps、超出就丢，画面占满码率 | 39% | 4.6% |
| 8 Mbps，丢包 1%，画面占满码率 | 30% | 7% |

带宽不够、画面占满码率时，2–10 Mbps 的中位延迟从 109–134 ms 降到 35–38 ms，引擎自己会降码率。

拖 2 秒停 2 秒，画面占满码率（晚到 100 ms 以上的帧 / 卡住的时间）：

| 网络 | 学上限之前 | 现在 |
| --- | --- | --- |
| 20 Mbps，路由器缓存 100 KB | 14% / 58% | 1% / 6% |
| 20 Mbps，缓存 300 KB | 20% / 38% | 0% / 0% |
| 平时 20 Mbps，短时能冲到 80 | 10% / 21% | 0% / 0% |
| 同上，再加 Wi-Fi 停顿 | 10% / 28% | 0% / 1% |
| 15 Mbps，往返 200 ms | 21% / 12% | 4% / 0% |
| 带宽在 6–20 Mbps 之间变（一直拖） | 12% / 20% | 5% / 3% |

平均码率在稳定的线路上几乎不变。代价：带宽突然变大后，要多花几秒才用满。

第一张表里，中转一列是三种走法的范围：TURN UDP、画面端走 TCP、被控端走 WebSocket。

**试过，没用或更差**

| 做法 | 结果 |
| --- | --- |
| 改 `jitterBufferTarget`、按最小往返时间调缓冲、音画拆成两个流、关声音 | 不是根因，改完没有稳定的好处 |
| 用 `bw_state` 判断拥堵 | 它把 Wi-Fi 停顿也算拥堵，一停就慢发。改看每次反馈里最不晚的那个包，加上丢包；流量很小时不算 |
| 用停顿后放出来的包测线速 | 测得过快，慢线路丢包从 1.5% 升到 21%。只用没被扣住的包，没测到之前不提速 |
| 给中转的 TCP 加 `TCP_NOTSENT_LOWAT` | 2 Mbps 跑 3 Mbps 的画面仍约 210 ms，没有差别，瓶颈在线路 |
| 标准的前向纠错（ULPFEC、FlexFEC） | 没做。Chrome 默认不收 FlexFEC；ULPFEC 和画面共用包序号，纠错包自己丢了也要等重传。主动重传所有浏览器都接受 |
| 学到的上限用满 100% | 编码器出的帧有大有小，贴着上限会反复排队，小缓存还会丢包。停在 93% 才稳 |
| 前面的帧没发完就跳过新帧（Mac H.265） | 更差。编码器把省下的额度全给下一帧，变成又大又少，慢线路上滚动从 60 帧掉到 3 帧 |
| 把 `DataRateLimits` 收紧到 0.1 秒、1.25 倍 | 开始动的第一帧几乎不变小，画质低 1–2 dB |
| Mac H.265 用低延迟码率控制 | 流量最少，但 2560×1600 每帧要编码约 20 ms，跟不上 60 帧，也不能中途切换 |
| 整屏换内容时先发小的一帧再补清晰（Mac H.265，1920×1200，线路 18 Mbps） | 普通模式做不好：运行中改 `MinAllowedFrameQP` 和逐帧的 `BaseFrameQP` 不起作用，只压这一帧的码率约快 30 ms。低延迟码率控制（`EnableLowLatencyRateControl`）支持逐帧 QP，新画面 138 → 77 ms 到，文字可读，总流量少一半，但没有采用：用过一次 `BaseFrameQP` 后编码器不再按码率走（目标 2 Mbps 发到 8–10 Mbps，重设码率也只恢复一部分）；窄线路上滚动时它自己丢九成帧；编码服务的 CPU 从单核 8.4% 到 13.9%；1920×1200 每帧的 p95 是 15–16 ms，2560×1600 近六成超时。要做就得自己逐帧控制码率 |
| Intel 的峰值从固定 100 Mbps 改成目标的 1–1.5 倍，缓冲改成 0.1–0.25 秒 | 看代码以为会冲过头，实测不会：滚动和拖动本来就不超过目标，改了几乎没有差别，0.1 秒的缓冲还低约 1 dB。NVIDIA 和 AMD 的缓冲没有实测，不动 |
| 用随机噪点当测试画面 | 高估编码器超出目标的程度。要用真实渲染的文字测 |
| 用成组包的到达速度当带宽 | 只反映短时能冲多快，限速的网络会高估几倍，只能当“值得去探”的提示 |
| 换传输通道来躲尖刺 | 没用。同一台电脑上 UU 也同时停顿，包是在 Wi-Fi 那一跳被扣住后一次放出的 |

**软件去不掉的**

- 中转的距离：两端离 VPS 远时，每一帧都要绕过去。只能靠转直连，或把中转放近（`deploy.sh install` 再改 DNS）。
- 100 ms 以上的停顿：包没到，谁都显示不了。只能一直多攒几帧来盖住，等于平时也慢那么多。
- 带宽突然从 20 降到 3 Mbps：仍要卡 0.6 秒左右，前 0.3 秒引擎还没发觉，路上积压的数据还要时间排空。
- 30 Mbps 被画面占满、又丢包 1%：仍有 11–33% 的时间卡住，比原来的 48–57% 好。

**排查顺序**

1. 分段测：被控端到路由器、控制端到它的网关、两端之间，各每 20 ms 发一个包，看 p99，不要只看平均。延迟像 98、79、58、39、20 这样递减，就是包被扣住后一次放出，多半是 Wi-Fi。
2. 对比其他软件时分开连，否则会互相抢同一个 Wi-Fi。
3. 最后才怀疑编码。

### 传文件和引擎

### 传文件和引擎

- 文件直传：直连时 `files.js` 接管网页的上传请求和下载链接，经画面那条连接里名为 `files` 的 DataChannel 传，host 再转给自己的本机 HTTP 服务，所以文件名、目录、权限逻辑和原来完全一样，host 只接受上传和下载这两种请求。走中转、旧版 exe、或直传中途断掉时，自动改走 VPS。内容已全部发出但没等到确认时报错，不重传，避免出现两份。超过 1 GB 的下载走 VPS，因为要先在浏览器里拼好。
- 引擎的收包窗口平时只有 8 KB，够键鼠用；`files` 通道打开时才换成 256 KB，并另设排在键鼠和剪贴板之后的发送队列。收到数据的回调在收发线程上，不能等磁盘，所以由每条流 1 MB 的额度限速。host 的磁盘读写仍受原版 `TransferPacer` 控制，画面变卡时会自动让路。
- 只靠丢包来减速，会把网络自己的排队区塞满，画面和键鼠跟着排队（真机下载时延迟 4 → 23 ms，慢上行会到几百毫秒）。所以 `sctp_limit_queue` 看延迟：比最短延迟多出 10 ms 就缩小发送窗口，起步也只发 16 KB。改动后看 `tests/sctp/bulk.c` 打印的 `input at most … ms late`，慢线路那两行应在 60 ms 内。
- 引擎不会处理“关闭 DataChannel”，浏览器等不到回应会断开整条连接。`files.js` 里不要调用 `channel.close()`。
- SCTP 重传超时原来固定 200 毫秒，往返超过 200 毫秒的线路会一直误判丢包、速度减半；现在按实测往返时间算。改动在 `sctp.c`、`sctp_data.c`，测试在 `tests/sctp/bulk.c`，用带延迟、限速和丢包的模拟线路。

### 画面编码

- Windows 的 H.264 原来每 4 秒强制发一个关键帧（H.265 是 2 分钟）。Intel 核显、1920×1080 文字，目标 16 Mbps 时那一帧 919 KB，要多等 459 ms；目标 5 Mbps 时 406 KB、737 ms。改成和 H.265 一样，最长等待降到 277 和 291 ms，画质高约 1 dB；丢包时接收端会自己要关键帧。
- AMD 编码器的固定码率会用 `FF` 填充字节凑满带宽。要用可变码率加 QP 下限 20。H.264 经 Media Foundation 设 `MinQP` 即可（RX 5700、2560x1440、上限 50 Mbps：只动鼠标 50 → 2.3 Mbps，静止 6.7 → 约 0）。HEVC 经 Media Foundation 时 `MinQP` 只对首个 I 帧生效，P 帧仍降到 QP 0，所以 `media/AmfHevc.cpp` 直接调用显卡驱动自带的 AMF，分别设 I 帧和 P 帧的下限；AMF 打不开时退回 `hevc_mf`，此时自动模式选 H.264。AMF 能一次收很多帧，提交前要等在途的少于 2 帧，否则延迟变大，编码器测速也会把它判为不合格。头文件在 `windows/third_party/AMF`（MIT，v1.4.35），版本号要取头文件和驱动两者中较小的，旧驱动会拒绝更新的版本号。
- 画面不动时每 250 毫秒才发一帧，静止时看到约 4–5 fps 是正常的。比较帧率前先确认桌面上有没有东西在动。

### Windows：防火墙、启动、卸载

- 免安装版不能假定已有防火墙放行规则。协助 host 传入 options，Host.cpp 跳过防火墙同步。核对实际 exe 路径、当前网络配置文件和 UDP 入站规则，不能用旧安装目录的规则判断。
- **单 exe 打开时要管理员权限**（用户决定）。原因是 Windows 的 UIPI：前台窗口的权限比我们高时（磁盘清理的“清理系统文件”、任务管理器、安装程序），远程键鼠在整个桌面上都失效，鼠标停在普通窗口上也一样。`SendInput` 照样返回成功，所以只能比较前台窗口进程和自己的完整性级别。
  - `portable.ps1` 只改单 exe 的清单为 `highestAvailable`：管理员账户打开时弹一次 UAC，普通账户不弹、照常能用。安装版仍是普通权限，要操作管理员窗口用它的“远程解锁”服务。不要改成 `requireAdministrator`，普通账户会打不开。
  - 单 exe 不能开机自启，也不显示“远程解锁”（装过服务的仍显示，好关掉）：它在“下载”文件夹里，谁都能替换，自动启动等于把管理员权限送出去；而且 Windows 登录时本来就不启动 Run 项里要提权的程序。以前勾过的，下次打开时清掉。
  - 有了权限后，防火墙规则会静默添加，所以原版在启动时自动放行直连 TCP 的那次同步要跳过（`Host.cpp`），否则没人要求也会开端口，还会抢走安装版的规则。
  - 从程序里打开浏览器要经过桌面进程（`openFromDesktop`），否则浏览器也带管理员权限。
  - 没有管理员权限时的退路在 `InputBlock.cpp`：按下鼠标或键盘时检查，被挡就自己开一个看不见的窗口，最小化再还原，它就能到最前面，再把前台交给桌面，同时让网页提示。直接 `SetForegroundWindow`、`ToggleDesktop`、新开资源管理器窗口都没用（真机试过）。由 `test_input_block` 守着。
  - UAC 确认框和锁屏在安全桌面上，有管理员权限也操作不了，只能提示对方自己点。
- 管理员账户下，UDP 放行规则 `TailRemote Assist (UDP)` 在首次点“获取连接码”时静默添加，退出时删掉。普通账户仍用独立的 `--sync-assist-firewall` 请求 UAC；取消也能用，只是更可能走中转。规则放行所有网络、任何来源，和原版安装版一样：以前只放行专用网络的本地子网，但端口猜中后包来自没见过的端口，会被 Windows 防火墙丢掉。引擎只理会带本次会话 ICE 密码签名的包。不可调用原版 --sync-firewall 代替，它还会放行直连 TCP。验证用新目录，避免旧规则掩盖问题；CI 由 `assist/e2e/firewall.ps1` 在干净 Windows 上验证。
  - 旧的单 exe 还开着时打开新的，新的会让旧的正常退出再接替（`replaceOlderSingleExe`，正在进行的协助会断）；不强杀，不动安装版。以前是新的自己退出，弹出来的仍是旧版。
- 要把一台电脑恢复成没用过的样子：右键托盘图标，点“清除数据并退出”，再删 exe。它清掉防火墙规则、注册表 `HKCU\Software\TailRemote` 和 Run 项、`%ProgramData%\TailRemote`、`%LOCALAPPDATA%\TailRemote`。装有安装版时不显示，因为两者共用设置；那时走 Windows 的卸载。
- 单 exe 没有卸载程序，退出后直接删掉即可，只剩设置。被强行结束或普通账户时，防火墙规则会留下，它只对那个路径的 exe 生效，风险很小。路由器端口不会残留。
- 卸载安装版后，安装目录里可能还剩 `TailRemote.exe`。卸载程序就是它自己，运行中删不掉，所以 `performUninstall` 先让后台 PowerShell 等它退出后删，再登记 `MOVEFILE_DELAY_UNTIL_REBOOT` 作保底。真机静默卸载后等 30 秒文件仍在，说明后台那步没成功，原因未查明；重启后文件确实会被删掉，只剩一个空文件夹。这是原版代码，fork 没改过。
- PowerShell 的 `Start-Process` 会在参数末尾多加一个空格，`--host ` 匹配不上，程序会按普通启动处理：电脑上装了原版就重新启动原版服务，然后自己退出（退出码 0）。脚本里用 `ProcessStartInfo` 且 `UseShellExecute=$false`。
- `Start-Process -WindowStyle Hidden` 会把子进程的 WinForms 窗口一起藏起来，远程键鼠会落到后面的真实窗口。测输入前先确认测试窗口可见、已被点中。

### 服务器和 DNS

- 换 DNS 服务商后 `.top` 可能残留旧 DS 记录，公共 DNS 会返回 SERVFAIL。用 `dig DS 域名` 核对。
- relay 中转端口要避开系统临时端口（Linux 默认 32768 以上），否则流量统计和防火墙会误伤其他连接。

### 测试

- 模拟路由器测试是 `assist/e2e/nat.sh`（Linux root，CI 的 `nat` 任务），路由器种类有 cone、strict、proxied（到 relay 不换端口、到别处换）、counting（按顺序换端口）、upnp（真的跑 miniupnpd，要用 legacy iptables 的表）。relay 必须绑定具体地址，监听 0.0.0.0 时 UDP 回包的来源地址会错，NAT 会丢掉。
- 延迟有两套测试，中位超限就失败，CI 每次都跑：`latency/latency.mjs` 模拟 8 种直连网络；`LATENCY=1 nat.sh …` 测 3 种中转走法各 3 种线路。
- 量延迟要用单调时钟。系统时间会被校时拨动（虚拟机里见过 0.3–1.3 秒），看起来像一段固定不散的延迟。macOS 上 Node 的 `hrtime` 对应 `CLOCK_MONOTONIC_RAW`，不是 `CLOCK_MONOTONIC`。
- `tc netem` 要先用 `ethtool` 关掉 tso/gso/gro，否则合并的大包会绕过限速和队列。
- 固定码率的视频测不出带宽不够时的表现。`host.c` 的 `fill` 和 `moves`（拖一下停一下）用解码器会跳过的填充单元，把每帧补到目标码率该有的大小。
- 模拟网络要去掉 offer 里网页自己的地址，否则开头的包会绕过模拟网络，引擎把基准延迟记低，之后一直以为在排队。
- Windows 不分大小写：测试用的 `Web` 不能解到仓库目录里，会和 `web` 合成一个。
- Playwright 的 `request` 事件不包含下载，判断文件走哪条路看 `download.url()` 是不是 `blob:`。
- CI 的 `deploy` 任务偶尔失败，是那台 GitHub 机器的 443 端口已被别的程序占用，重跑换一台就过。`install` 现在会先检查 80 和 443，并写出是谁占的；还不知道是哪个程序。
- `nat` 里浏览器报 `ERR_NETWORK_CHANGED`，是同时搭别的模拟网络时地址变了，`assist.mjs` 会重新打开页面。
- CI 的 `macos` 任务会长时间排队，15 分钟分不到机器就算失败（“not acquired by Runner”），是 GitHub 的 Mac 机器不够，重跑即可。它不影响 Windows 的 exe。
- Mac 剪贴板只有清空时 `changeCount` 加一，随后写入内容不再加，有的程序还一种一种格式地写。只看计数，轮询落在中间就会漏掉这次复制，所以计数和类型列表要一起比较。
- 测试里 `osascript` 复制文件，约三次有一次只清空、内容没写进去就退出了，剪贴板一直是空的，看起来像 App 漏发。所以测试写完要确认，不在就重写。
- Mac 端到端测试要用 `TAILREMOTE_UI_TEST=1` 构建的 app，`assist.mjs` 通过标准输入按按钮。在有人用的 Mac 上加 `--gentle`：不点击、不动剪贴板。正式版构建去掉了反射信息，Swift 枚举不能直接打印成名字。
- CI 偶发失败先别当成机器慢。`testStalledDownloadAllowsOtherConnectionsAndReleasesFile` 时过时不过，是上游 Mac 版的真问题：下载中途对方重置连接，`NWConnection` 进入 `.failed` 后不会通知还没发完的发送，文件和连接一直占到 300 秒超时。要在 `.failed` 时调用 `cancel()`（`TailHTTP.swift`）。本机没有 Xcode，可以用 `swiftc` 单独编译 `TailHTTP.swift` 加一个小客户端来复现。
- CI 的端到端测试只检查键鼠消息已发出，没有检查对方电脑真的收到输入。
- 真机测试手动加的防火墙规则（如 `TailRemote-Assist-LAN-Test`）卸载程序不会删，测完要当场用管理员权限删掉。

## 测试

```sh
(cd assist && go test -race ./...)
node --test tests/*.test.mjs
node assist/e2e/assist.mjs --relay <relay> --host <devhost> --engine <enginehost> --video <h264> [--relay-only | --find-direct | --no-udp]
node assist/e2e/assist.mjs --relay <relay> --host <TailRemote.app> [--gentle] [同上]
node assist/e2e/latency/latency.mjs <latencyhost> <h264>
```

各程序怎么编译见 `assist.yml` 的 `nat` 任务。`.github/workflows/assist.yml` 编译 Windows 版，再在五台机器上同时用真实程序跑同一套端到端测试：程序用固定端口，一台机器只能跑一种，exe 加密后在任务之间传递。`panel.ps1` 通过 UI Automation 点主界面，并上传界面截图。

真机测试的两端脚本含真实地址，放在服务器自己的私有运维目录 `assist/live-test`，约 2 分钟跑完一轮。

## 状态（2026-12-30）

**已上线**

- 远程协助：在清空过的 Windows 上从第一次打开测到远程控制。真机（RX 5700）验证过出码、键鼠、直连、中转切直连、路由器开端口和关闭、传文件、关网页即断、UAC 没人理时约 2 分钟后照样出码。
- 真机直连实测：传文件约 10 MB/s，走 VPS 2.8 MB/s；下载 200 MB 时画面没有卡顿，延迟只多 10 ms；被控端 CPU 约一个核的 10%，内存 45 MB；静止约 0，只动鼠标 0.16 Mbps。
- 动态密码、新网页、下载图解、代理提示、去掉闪烁：公网上验证过登录和下载，还没有和真实 Windows 连过。还在用长密码的旧服务器，要先放好 `login.key`、把 systemd 里的 `-password-file` 改成 `-login-key-file`，再 `update`；退回长密码版本时参数也要改回去，否则起不来。

- 低延迟改动（见“画面延迟”）：Windows 版 2026-12-30 发布，还没在真机上试。用户的 Mac 也是这一版。
- Mac 用连接码被控制、按带宽学习码率、版本号后缀、下载页按系统选择：2026-12-30 上线，版本 `2.5.1+62`，用户的 Mac 也装了。Mac 在本机四种网络（直连、只走中转、封 UDP、先中转再直连）的端到端测试都过，GitHub 的 Mac 上连同点击和复制文件也都过。
- Windows 的 H.264 不再定时发关键帧：2026-12-30 发布，版本 `2.5.1+65`，只在 Intel 核显上用编码器测过，没有真机连接过。

**没测过、没查明**

- `nat.sh` 的 `viewer proxied, host cone` 在 GitHub 上失败过一次：约 17 秒后重连，还是没有画面。新旧代码随后各重复几十次、共 102 次都正常。现在失败时会打印候选地址和收包情况，再出现就从那里查。
- 从下载到出码，在一台没装过的 Mac 上走一遍（被拦、授权两项、重新打开）。图解是照系统文案画的。
- `deploy.sh install` 用真实域名签证书。
- 真机重连时出现过一次 `/api/offer` 404；静默卸载安装版后 exe 要等重启才消失。
- 没买代码签名证书（用户决定），所以下载后双击会有 SmartScreen 提示。
